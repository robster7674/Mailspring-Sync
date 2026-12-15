//
//  LocalStoreWorker.hpp
//  MailSync
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#ifndef LocalStoreWorker_hpp
#define LocalStoreWorker_hpp

#include <stdio.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <MailCore/MailCore.h>

#include "Account.hpp"
#include "MailStore.hpp"
#include "MailProcessor.hpp"
#include "Folder.hpp"
#include "json.hpp"

using namespace mailcore;
using namespace nlohmann;
using namespace std;

/*
 Syncs a local archive account (provider "local") in place of the IMAP SyncWorkers.

 The files under the account's archive_path are the source of truth and the database rows
 are an index of them that can always be rebuilt. Every directory under the root is a folder
 (nested directories give "Parent/Child" paths) and every *.eml file in it is one message,
 stored byte for byte as received. Each folder directory holds an index file that gives every
 message a stable synthetic UID and its IMAP-style flags, so MessageFolder.remoteUID > 0 and
 the rest of the engine's placement bookkeeping work as they do for IMAP folders.

 Directories and files whose names start with "." are ignored, which keeps the index files
 and any staging directories out of the folder list.
*/
class LocalStoreWorker {
    MailStore * store;
    MailProcessor * processor;
    shared_ptr<Account> account;
    shared_ptr<spdlog::logger> logger;

public:
    static const string INDEX_FILENAME;
    static const string DEFAULT_FOLDER;

    LocalStoreWorker(shared_ptr<Account> account);
    ~LocalStoreWorker();

    // Scans and processes tasks until the process exits, rescanning on wake-workers.
    void run();

    // One pass: brings the folders and messages in the database in line with the disk.
    void scan();

    // need-bodies from the client: read these messages' files again on the next pass.
    // Called from the main thread.
    void queueBodiesToIngest(const vector<string> & messageIds);

private:
    std::mutex bodiesMtx;
    vector<string> bodiesToIngest;

    string rootPath();
    vector<string> folderPathsOnDisk();
    shared_ptr<Folder> ensureFolder(const string & path);
    void scanFolder(Folder & folder);
    bool ingestFile(Folder & folder, const string & filePath, uint32_t uid, MessageFlag flags, bool withBody);
    bool hasBody(const string & messageId);
    void ingestQueuedBodies();

    json readIndex(const string & dir);
    void writeIndex(const string & dir, json & index);
};

#endif /* LocalStoreWorker_hpp */
