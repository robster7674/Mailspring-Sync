//
//  LocalStoreWorker.cpp
//  MailSync
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "LocalStoreWorker.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>

#ifdef _MSC_VER
#include <io.h>
#else
#include <unistd.h>
#endif

#include "MailUtils.hpp"
#include "MailStoreTransaction.hpp"
#include "Message.hpp"
#include "Task.hpp"
#include "TaskProcessor.hpp"
#include "SyncException.hpp"
#include "constants.h"
#include <StanfordCPPLib/exceptions.h>

namespace fs = std::filesystem;

const string LocalStoreWorker::INDEX_FILENAME = ".mailspring-index.json";
const string LocalStoreWorker::DEFAULT_FOLDER = "Archive";

// How often the archive is rescanned when nothing wakes the worker. Changes made through
// Mailspring wake it at once; this only picks up files changed by hand.
static const int LOCAL_RESCAN_INTERVAL_SEC = 5 * 60;

// Mail added to the archive by hand has usually been read already.
static const int DEFAULT_FLAGS = MessageFlagSeen;

static bool isHidden(const fs::path & p) {
    string name = p.filename().u8string();
    return name.empty() || name[0] == '.';
}

static bool isMessageFile(const fs::directory_entry & entry) {
    std::error_code ec;
    if (!entry.is_regular_file(ec) || isHidden(entry.path())) {
        return false;
    }
    string ext = entry.path().extension().u8string();
    transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".eml";
}

// Only top-level directories get roles: "2019/Sent" is a folder of old sent mail, not the
// account's Sent folder.
static string roleForLocalPath(const string & path) {
    if (path.find('/') != string::npos) {
        return "";
    }
    string name = path;
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if (name == "inbox") {
        return "inbox";
    }
    auto common = COMMON_FOLDER_NAMES.find(name);
    return common == COMMON_FOLDER_NAMES.end() ? "" : common->second;
}

static Data * readFile(const string & path) {
#ifdef _MSC_VER
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    return Data::dataWithContentsOfFile(AS_WIDE_MCSTR(convert.from_bytes(path)));
#else
    return Data::dataWithContentsOfFile(AS_MCSTR(path));
#endif
}

LocalStoreWorker::LocalStoreWorker(shared_ptr<Account> account) :
    store(new MailStore()),
    account(account),
    logger(spdlog::get("logger"))
{
    processor = new MailProcessor(account, store);
}

LocalStoreWorker::~LocalStoreWorker() {
    delete processor;
    delete store;
}

string LocalStoreWorker::rootPath() {
    return account->archivePath();
}

void LocalStoreWorker::run() {
    while (true) {
        uint64_t wake = MailUtils::workerWakeGeneration();
        try {
            scan();
            ingestQueuedBodies();
            TaskProcessor { account, store, nullptr }.performRemoteForQueuedTasks();
            SharedDeltaStream()->endConnectionError(account->id());
        } catch (SyncException & ex) {
            exceptions::logCurrentExceptionWithStackTrace();
            SharedDeltaStream()->beginConnectionError(account->id());
        } catch (fs::filesystem_error & ex) {
            // The archive is on a drive that is missing or unreadable. Report it the way an
            // unreachable server is reported and try again later.
            logger->error("Local archive at {} could not be read: {}", rootPath(), ex.what());
            SharedDeltaStream()->beginConnectionError(account->id());
        } catch (json::exception & ex) {
            // An index edited by hand into the wrong shape. Leave it for the user to fix.
            logger->error("Local archive at {} has an index that could not be used: {}", rootPath(), ex.what());
            SharedDeltaStream()->beginConnectionError(account->id());
        }
        MailUtils::sleepWorkerUntilWakeOrSec(LOCAL_RESCAN_INTERVAL_SEC, wake);
    }
}

void LocalStoreWorker::queueBodiesToIngest(const vector<string> & messageIds) {
    std::lock_guard<std::mutex> lock(bodiesMtx);
    bodiesToIngest.insert(bodiesToIngest.end(), messageIds.begin(), messageIds.end());
}

vector<string> LocalStoreWorker::folderPathsOnDisk() {
    fs::path root = fs::u8path(rootPath());
    fs::create_directories(root);

    // An unreadable directory (lost+found at the root of a drive) is left out rather than
    // stopping every scan.
    vector<string> paths;
    auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied);
    for (auto end = fs::recursive_directory_iterator(); it != end; ++it) {
        std::error_code ec;
        if (!it->is_directory(ec)) {
            continue;
        }
        if (isHidden(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        paths.push_back(fs::relative(it->path(), root).generic_u8string());
    }
    if (paths.empty()) {
        fs::create_directories(root / fs::u8path(DEFAULT_FOLDER));
        paths.push_back(DEFAULT_FOLDER);
    }
    sort(paths.begin(), paths.end());
    return paths;
}

shared_ptr<Folder> LocalStoreWorker::ensureFolder(const string & path) {
    string id = MailUtils::idForFolder(account->id(), path);
    auto folder = store->find<Folder>(Query().equal("id", id));
    if (folder) {
        return folder;
    }
    folder = make_shared<Folder>(id, account->id(), 0);
    folder->setPath(path);

    // One folder per role: a second "Sent" (say "sent" beside "Sent" on a case-sensitive
    // disk) stays an ordinary folder.
    string role = roleForLocalPath(path);
    if (role != "" && store->find<Folder>(Query().equal("accountId", account->id()).equal("role", role))) {
        role = "";
    }
    folder->setRole(role);
    folder->localStatus()[LS_SYNCED_MIN_UID] = 1;
    store->save(folder.get());
    logger->info("Local archive: added folder {}", path);
    return folder;
}

void LocalStoreWorker::scan() {
    time_t passStartedAt = time(0);
    vector<string> paths = folderPathsOnDisk();
    set<string> pathsOnDisk(paths.begin(), paths.end());

    // Folders whose directories are gone. Their messages are kept as orphans until the end of
    // the pass, so a directory that was renamed or moved keeps its messages (and their
    // metadata) when its files are found under the new path.
    auto existing = store->findAll<Folder>(Query().equal("accountId", account->id()));
    for (auto & folder : existing) {
        if (pathsOnDisk.count(folder->path())) {
            continue;
        }
        logger->info("Local archive: folder {} is no longer on disk", folder->path());
        string folderId = folder->id();
        processor->refreshMessages(store->messageIdsWithPlacementsInFolder(folderId), UnplacedMessages::KeepAsOrphan,
                                   "localRemoveFolder", [&](const vector<string> & chunk) {
                                       store->deletePlacementsForFolder(folderId, chunk);
                                       return chunk;
                                   });
        store->remove(folder.get());
    }

    for (auto & path : paths) {
        auto folder = ensureFolder(path);
        scanFolder(*folder);
    }

    // Every folder was read in full above, so a message still without a copy now is gone from
    // the disk: one that moved to another folder, even a renamed directory, was found there
    // during this pass. (A file moved by hand into a folder this pass had already read is
    // only found on the next one, as a new message.)
    processor->sweepExpiredOrphans(time(0) + 1, passStartedAt);
}

void LocalStoreWorker::scanFolder(Folder & folder) {
    fs::path dir = fs::u8path(rootPath()) / fs::u8path(folder.path());
    string dirPath = dir.u8string();
    json index = readIndex(dirPath);
    json & entries = index["messages"];
    bool indexChanged = false;

    // A UID is never handed out twice, even if uidnext was edited down by hand.
    uint32_t uidnext = index["uidnext"].get<uint32_t>();
    for (auto & item : entries.items()) {
        uidnext = max(uidnext, item.value()["uid"].get<uint32_t>() + 1);
    }

    // Assign UIDs to new files in name order, so a fresh index numbers them predictably.
    vector<string> files;
    for (auto & entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied)) {
        if (isMessageFile(entry)) {
            files.push_back(entry.path().filename().u8string());
        }
    }
    sort(files.begin(), files.end());
    set<string> filesOnDisk(files.begin(), files.end());

    for (auto & name : files) {
        if (!entries.count(name)) {
            entries[name] = {{"uid", uidnext}, {"flags", DEFAULT_FLAGS}};
            uidnext++;
            indexChanged = true;
        }
    }
    for (auto it = entries.begin(); it != entries.end();) {
        if (!filesOnDisk.count(it.key())) {
            it = entries.erase(it);
            indexChanged = true;
        } else {
            ++it;
        }
    }
    if (index["uidnext"] != uidnext) {
        index["uidnext"] = uidnext;
        indexChanged = true;
    }
    if (indexChanged) {
        writeIndex(dirPath, index);
    }

    // UIDs from a different index (a rebuilt or replaced one) may name other files than the
    // ones the database placed at them. Drop every placement and place the files again:
    // the messages are kept as orphans and found again under their new UIDs.
    json & ls = folder.localStatus();
    if (ls.count(LS_UIDVALIDITY) && ls[LS_UIDVALIDITY] != index["uidvalidity"]) {
        logger->info("Local archive: index of {} was replaced, placing its files again", folder.path());
        Query all = Query().equal("folderId", folder.id());
        processor->deleteVanishedPlacements(folder, all);
    }

    map<uint32_t, MessageAttributes> local = store->fetchMessagesAttributesInRange(RangeMake(1, UINT64_MAX), folder);

    vector<uint32_t> vanished;
    set<uint32_t> uidsOnDisk;
    for (auto & item : entries.items()) {
        uidsOnDisk.insert(item.value()["uid"].get<uint32_t>());
    }
    for (auto & pair : local) {
        if (!uidsOnDisk.count(pair.first)) {
            vanished.push_back(pair.first);
        }
    }
    if (vanished.size()) {
        processor->deleteVanishedPlacements(folder, vanished);
    }

    int ingested = 0;
    for (auto & item : entries.items()) {
        AutoreleasePool pool;
        uint32_t uid = item.value()["uid"].get<uint32_t>();
        MessageFlag flags = (MessageFlag)item.value()["flags"].get<int>();
        bool known = local.count(uid) > 0;
        if (known) {
            auto & attrs = local[uid];
            bool unread = !(flags & MessageFlagSeen);
            bool starred = flags & MessageFlagFlagged;
            if (attrs.unread == unread && attrs.starred == starred) {
                continue;
            }
        }
        if (ingestFile(folder, (dir / fs::u8path(item.key())).u8string(), uid, flags, !known)) {
            ingested += known ? 0 : 1;
        }
    }
    if (ingested) {
        logger->info("Local archive: ingested {} messages into {}", ingested, folder.path());
    }

    // The client reads these to show sync progress. A local folder is always complete.
    auto fresh = store->find<Folder>(Query().equal("id", folder.id()));
    if (fresh) {
        json & freshStatus = fresh->localStatus();
        size_t count = entries.size();
        json next = {
            {LS_BUSY, false},
            {LS_UIDNEXT, index["uidnext"]},
            {LS_SYNCED_MIN_UID, 1},
            {LS_BODIES_PRESENT, count},
            {LS_BODIES_WANTED, count},
            {LS_UIDVALIDITY, index["uidvalidity"]},
        };
        bool changed = false;
        for (auto & item : next.items()) {
            if (!freshStatus.count(item.key()) || freshStatus[item.key()] != item.value()) {
                freshStatus[item.key()] = item.value();
                changed = true;
            }
        }
        if (changed) {
            store->save(fresh.get());
        }
    }
}

bool LocalStoreWorker::ingestFile(Folder & folder, const string & filePath, uint32_t uid, MessageFlag flags, bool withBody) {
    Data * data = readFile(filePath);
    if (data == nullptr) {
        logger->error("Local archive: could not read {}", filePath);
        return false;
    }
    MessageParser * parser = MessageParser::messageParserWithData(data);
    if (parser == nullptr) {
        logger->error("Local archive: could not parse {}", filePath);
        return false;
    }

    IMAPMessage * mMsg = new IMAPMessage();
    mMsg->autorelease();
    mMsg->setUid(uid);
    mMsg->setFlags(flags);
    mMsg->setOriginalFlags(flags);
    mMsg->setSize(data->length());
    mMsg->setHeader(parser->header());
    mMsg->setMainPart(parser->mainPart());

    auto message = processor->insertFallbackToUpdateMessage(mMsg, folder, time(0));
    // A second copy of a message (the same mail in two folders, or saved twice) maps to the
    // same row. Its body is stored already, and storing it again would add its text to the
    // thread's search index a second time.
    if (message && withBody && !hasBody(message->id())) {
        processor->retrievedMessageBody(message.get(), parser);
    }
    return message != nullptr;
}

bool LocalStoreWorker::hasBody(const string & messageId) {
    SQLite::Statement query(store->db(), "SELECT 1 FROM MessageBody WHERE id = ? AND value IS NOT NULL");
    query.bind(1, messageId);
    return query.executeStep();
}

// The client asks for a body it cannot find. Every body is stored on ingest, so the row is
// missing one because storing it failed or the file was replaced: read the file again.
void LocalStoreWorker::ingestQueuedBodies() {
    vector<string> ids;
    {
        std::lock_guard<std::mutex> lock(bodiesMtx);
        ids.swap(bodiesToIngest);
    }
    for (auto & id : ids) {
        AutoreleasePool pool;
        auto message = store->find<Message>(Query().equal("id", id));
        if (!message || message->accountId() != account->id()) {
            continue;
        }
        SQLite::Statement placements(store->db(), "SELECT folderId, remoteUID FROM MessageFolder WHERE messageId = ? AND remoteUID > 0");
        placements.bind(1, id);
        bool done = false;
        while (!done && placements.executeStep()) {
            auto folder = store->find<Folder>(Query().equal("id", placements.getColumn("folderId").getString()));
            if (!folder) {
                continue;
            }
            uint32_t uid = (uint32_t)placements.getColumn("remoteUID").getInt64();
            fs::path dir = fs::u8path(rootPath()) / fs::u8path(folder->path());
            json index = readIndex(dir.u8string());
            for (auto & item : index["messages"].items()) {
                if (item.value()["uid"].get<uint32_t>() != uid) {
                    continue;
                }
                Data * data = readFile((dir / fs::u8path(item.key())).u8string());
                MessageParser * parser = data ? MessageParser::messageParserWithData(data) : nullptr;
                if (parser) {
                    processor->retrievedMessageBody(message.get(), parser);
                    done = true;
                }
                break;
            }
        }
        if (!done) {
            logger->error("Local archive: no readable file holds message {}", id);
        }
    }
}

json LocalStoreWorker::readIndex(const string & dir) {
    fs::path path = fs::u8path(dir) / fs::u8path(INDEX_FILENAME);
    json index = {};
    std::ifstream in(path);
    if (in.good()) {
        try {
            in >> index;
        } catch (json::exception & ex) {
            // Keep the unreadable file for inspection rather than overwriting the only record
            // of the folder's flags. The rebuilt index has a new uidvalidity, so the scan
            // places the folder's files again under their new UIDs.
            fs::path bad = path;
            bad += ".corrupt-" + to_string(time(0));
            in.close();
            fs::rename(path, bad);
            logger->error("Local archive: index {} was unreadable ({}), moved to {}", path.u8string(), ex.what(), bad.u8string());
            index = {};
        }
    }
    if (!index.is_object()) {
        index = json::object();
    }
    if (!index.count("version")) index["version"] = 1;
    if (!index.count("uidvalidity")) index["uidvalidity"] = (uint32_t)time(0);
    if (!index.count("uidnext")) index["uidnext"] = 1;
    if (!index.count("messages") || !index["messages"].is_object()) index["messages"] = json::object();
    return index;
}

// Written to a temporary file, synced to disk and renamed over the old index, so a crash or
// power loss leaves either the old index or the new one and never a partial file.
void LocalStoreWorker::writeIndex(const string & dir, json & index) {
    fs::path path = fs::u8path(dir) / fs::u8path(INDEX_FILENAME);
    fs::path tmp = path;
    tmp += ".tmp";
    string contents = index.dump(1);

#ifdef _MSC_VER
    FILE * out = _wfopen(tmp.wstring().c_str(), L"wb");
#else
    FILE * out = fopen(tmp.c_str(), "wb");
#endif
    if (out == nullptr) {
        throw SyncException("local-archive-write", "Could not open " + tmp.u8string(), true);
    }
    bool ok = fwrite(contents.data(), 1, contents.size(), out) == contents.size() && fflush(out) == 0;
#ifdef _MSC_VER
    ok = ok && _commit(_fileno(out)) == 0;
#else
    ok = ok && fsync(fileno(out)) == 0;
#endif
    ok = (fclose(out) == 0) && ok;
    if (!ok) {
        throw SyncException("local-archive-write", "Could not write " + tmp.u8string(), true);
    }
    fs::rename(tmp, path);
}
