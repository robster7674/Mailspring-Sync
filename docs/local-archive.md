# Local archive accounts

A local archive is an account with `provider: "local"` whose mail lives in files on disk
instead of on an IMAP server. The client starts one mailsync process for it, like any other
account; in `sync` mode that process runs `LocalStoreWorker` (plus the metadata workers)
instead of the IMAP `SyncWorker`s, DAV and contacts threads.

## Account

```json
{ "provider": "local", "settings": { "archive_path": "/home/me/Mail Archive" } }
```

`Account::valid()` requires only `archive_path`. `--mode test` creates the directory if
needed and checks it can be written to.

## On disk

```
<archive_path>/
  INBOX/
    .mailspring-index.json
    a.eml
  Projects/
    2024/
      .mailspring-index.json
      c.eml
```

- Every directory is a folder; nested directories give `Parent/Child` paths. Top-level
  directories named like a standard folder (Inbox, Sent, Trash...) get its role, one folder per role. With no
  directories at all, an `Archive` folder is created.
- Every `*.eml` file is one message, kept byte for byte. Names starting with `.` are ignored.
- The index gives each file a synthetic UID and its IMAP flag bits (`\Seen` = 1,
  `\Flagged` = 4, ...), so `MessageFolder.remoteUID > 0` holds as it does for IMAP:

  ```json
  { "version": 1, "uidvalidity": 1765790000, "uidnext": 3,
    "messages": { "a.eml": { "uid": 1, "flags": 1 }, "b.eml": { "uid": 2, "flags": 4 } } }
  ```

  UIDs are never reused. Files without an entry get the next UID and `\Seen`. The index is
  written to a temporary file and renamed into place. An unreadable index is moved aside as
  `.mailspring-index.json.corrupt-<time>` and rebuilt. When a folder's `uidvalidity` changes
  (a rebuilt or replaced index), its files are placed again under their new UIDs.

## Sync

The files are the source of truth and the database is an index of them. Each pass reads every
folder: new files are parsed with `MessageParser` and go through
`MailProcessor::insertFallbackToUpdateMessage` and `retrievedMessageBody`, so threading,
contacts and `ThreadSearch` work unchanged; flag changes in the index update the message;
removed files and directories drop their placements, and messages left without one at the end
of the pass are removed (a file moved between folders, or a renamed directory, is found again
in the same pass and keeps its message and metadata). There is no
body window and no body purge.

A pass runs at launch, on `wake-workers`, after a task is queued, and every 5 minutes.
`need-bodies` re-reads the named messages' files.
`--mode reset` deletes the account's rows and never touches the files; the next launch
rebuilds the database from them with the same UIDs.

## Tasks

Only tasks that need no mail server are accepted (`TaskProcessor::localArchiveSupportsTask`:
metadata, feature usage, role mapping). Others are refused before their local phase, with
error key `local-archive-unsupported`, so the database never disagrees with the files.
`search-remote` is answered at once with `done` and error `local-archive-unsupported`
(search uses the local index), and `sync-calendar` is ignored.

## Status

Milestone M0 of the local archive plan: read-only archive. Still to come: flag, move and
folder tasks written back to disk (M1), and the cross-account "Archive locally" tasks (M2/M3).
