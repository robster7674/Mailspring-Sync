//
//  LocalStoreWorker.cpp
//  MailSync
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "LocalStoreWorker.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>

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
    if (!entry.is_regular_file() || isHidden(entry.path())) {
        return false;
    }
    string ext = entry.path().extension().u8string();
    transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".eml";
}

static string roleForLocalPath(const string & path) {
    string name = path.substr(path.find_last_of('/') == string::npos ? 0 : path.find_last_of('/') + 1);
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if (name == "inbox") {
        return "inbox";
    }
    auto common = COMMON_FOLDER_NAMES.find(name);
    return common == COMMON_FOLDER_NAMES.end() ? "" : common->second;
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
            performRemoteTasks();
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

vector<string> LocalStoreWorker::folderPathsOnDisk() {
    fs::path root = fs::u8path(rootPath());
    fs::create_directories(root);

    vector<string> paths;
    auto it = fs::recursive_directory_iterator(root);
    for (auto end = fs::recursive_directory_iterator(); it != end; ++it) {
        if (!it->is_directory()) {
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
    folder->setRole(roleForLocalPath(path));
    folder->localStatus()[LS_SYNCED_MIN_UID] = 1;
    store->save(folder.get());
    logger->info("Local archive: added folder {}", path);
    return folder;
}

void LocalStoreWorker::scan() {
    time_t passStartedAt = time(0);
    vector<string> paths = folderPathsOnDisk();
    set<string> pathsOnDisk(paths.begin(), paths.end());

    // Folders whose directories are gone: detach their messages, then remove them.
    auto existing = store->findAll<Folder>(Query().equal("accountId", account->id()));
    for (auto & folder : existing) {
        if (pathsOnDisk.count(folder->path())) {
            continue;
        }
        logger->info("Local archive: folder {} is no longer on disk", folder->path());
        processor->detachMessagesFromFolder(folder->id());
        vector<string> placed;
        {
            MailStoreTransaction transaction{store, "localRemoveFolder"};
            store->remove(folder.get());
            placed = store->deletePlacementsForFolder(folder->id());
            transaction.commit();
        }
        processor->refreshMessages(placed, UnplacedMessages::Remove, "localRemoveFolder");
    }

    for (auto & path : paths) {
        auto folder = ensureFolder(path);
        scanFolder(*folder);
    }

    // Every folder was read in full above, so orphans from before this pass can go.
    processor->sweepExpiredOrphans(passStartedAt, passStartedAt);
}

void LocalStoreWorker::scanFolder(Folder & folder) {
    fs::path dir = fs::u8path(rootPath()) / fs::u8path(folder.path());
    string dirPath = dir.u8string();
    json index = readIndex(dirPath);
    json & entries = index["messages"];
    bool indexChanged = false;

    // Assign UIDs to new files in name order, so a fresh index numbers them predictably.
    vector<string> files;
    for (auto & entry : fs::directory_iterator(dir)) {
        if (isMessageFile(entry)) {
            files.push_back(entry.path().filename().u8string());
        }
    }
    sort(files.begin(), files.end());
    set<string> filesOnDisk(files.begin(), files.end());

    for (auto & name : files) {
        if (!entries.count(name)) {
            uint32_t uid = index["uidnext"].get<uint32_t>();
            index["uidnext"] = uid + 1;
            entries[name] = {{"uid", uid}, {"flags", DEFAULT_FLAGS}};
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
    if (indexChanged) {
        writeIndex(dirPath, index);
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

        string filePath = (dir / fs::u8path(item.key())).u8string();
#ifdef _MSC_VER
        wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
        Data * data = Data::dataWithContentsOfFile(AS_WIDE_MCSTR(convert.from_bytes(filePath)));
#else
        Data * data = Data::dataWithContentsOfFile(AS_MCSTR(filePath));
#endif
        if (data == nullptr) {
            logger->error("Local archive: could not read {}", filePath);
            continue;
        }
        MessageParser * parser = MessageParser::messageParserWithData(data);
        if (parser == nullptr) {
            logger->error("Local archive: could not parse {}", filePath);
            continue;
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
        if (message && !known) {
            processor->retrievedMessageBody(message.get(), parser);
            ingested++;
        }
    }
    if (ingested) {
        logger->info("Local archive: ingested {} messages into {}", ingested, folder.path());
    }

    // The client reads these to show sync progress. A local folder is always complete.
    auto fresh = store->find<Folder>(Query().equal("id", folder.id()));
    if (fresh) {
        json & ls = fresh->localStatus();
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
            if (!ls.count(item.key()) || ls[item.key()] != item.value()) {
                ls[item.key()] = item.value();
                changed = true;
            }
        }
        if (changed) {
            store->save(fresh.get());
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
            // of the folder's UIDs and flags. Starting over renumbers the messages, which the
            // scan then treats as new copies of the same messages.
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

// Written to a temporary file, flushed and renamed over the old index, so a crash leaves
// either the old index or the new one and never a partial file.
void LocalStoreWorker::writeIndex(const string & dir, json & index) {
    fs::path path = fs::u8path(dir) / fs::u8path(INDEX_FILENAME);
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << index.dump(1);
        out.flush();
        if (!out.good()) {
            throw SyncException("local-archive-write", "Could not write " + tmp.u8string(), true);
        }
    }
    fs::rename(tmp, path);
}

void LocalStoreWorker::performRemoteTasks() {
    TaskProcessor taskProcessor{account, store, nullptr};
    taskProcessor.cleanupOldTasksAtRuntime();

    SQLite::Statement statement(store->db(), "SELECT rowid, data FROM Task WHERE accountId = ? AND status = \"remote\" AND rowid > ?");
    int rowid = -1;
    vector<shared_ptr<Task>> tasks;
    do {
        tasks = {};
        statement.bind(1, account->id());
        statement.bind(2, rowid);
        while (statement.executeStep()) {
            tasks.push_back(make_shared<Task>(statement));
            rowid = max(rowid, statement.getColumn("rowid").getInt());
        }
        statement.reset();
        for (auto & task : tasks) {
            taskProcessor.performRemote(task.get());
        }
    } while (tasks.size() > 0);
}
