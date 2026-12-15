"""Local archive accounts (provider "local"): a directory of .eml files synced by
LocalStoreWorker instead of an IMAP server. No mail server is started for these cases."""

import json
import time
from pathlib import Path

import pytest

from harness import mailgen
from harness.mailsync import MailsyncProcess

INDEX = ".mailspring-index.json"


def local_account(archive: Path, account_id: str = "c0ffee-local") -> dict:
    return {
        "id": account_id,
        "__cls": "Account",
        "provider": "local",
        "emailAddress": "archive@local.test",
        "name": "Local Archive",
        "settings": {"archive_path": str(archive)},
        "aliases": [],
        "label": "Local Archive",
    }


def write_eml(folder: Path, name: str, raw: bytes) -> Path:
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / name
    path.write_bytes(raw)
    return path


def rows(proc, sql, *args):
    with proc.db() as c:
        return c.execute(sql, args).fetchall()


def message_count(proc) -> int:
    return rows(proc, "SELECT COUNT(*) AS n FROM Message")[0]["n"]


@pytest.fixture
def archive(tmp_path):
    root = tmp_path / "archive"
    write_eml(root / "INBOX", "a.eml", mailgen.message(1))
    write_eml(root / "INBOX", "b.eml", mailgen.message(2))
    write_eml(root / "Projects" / "2024", "c.eml", mailgen.message(3, subject="Nested folder"))
    return root


@pytest.fixture
def proc(tmp_path, archive):
    p = MailsyncProcess(local_account(archive), tmp_path / "work")
    yield p
    p.stop()


def test_ingests_folders_messages_and_bodies(proc, archive):
    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="3 messages ingested")

    folders = proc.db_folders()
    assert set(folders) == {"INBOX", "Projects", "Projects/2024"}
    assert folders["INBOX"]["role"] == "inbox"
    assert folders["INBOX"]["localStatus"]["busy"] is False
    assert folders["INBOX"]["localStatus"]["bodiesPresent"] == 2

    bodies = rows(proc, "SELECT COUNT(*) AS n FROM MessageBody WHERE value IS NOT NULL")[0]["n"]
    assert bodies == 3
    uids = rows(proc, "SELECT remoteUID FROM MessageFolder ORDER BY remoteUID")
    assert all(r["remoteUID"] > 0 for r in uids)
    # Archived mail added by hand counts as read.
    assert rows(proc, "SELECT COUNT(*) AS n FROM Message WHERE unread = 1")[0]["n"] == 0
    # Full-text search covers the archive like any other account.
    assert rows(proc, "SELECT COUNT(*) AS n FROM ThreadSearch WHERE ThreadSearch MATCH 'Nested'")[0]["n"] == 1

    index = json.loads((archive / "INBOX" / INDEX).read_text())
    assert {k: v["uid"] for k, v in index["messages"].items()} == {"a.eml": 1, "b.eml": 2}
    assert index["uidnext"] == 3


def test_follows_files_added_removed_and_flagged_on_disk(proc, archive):
    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="initial ingest")

    write_eml(archive / "INBOX", "d.eml", mailgen.message(4))
    (archive / "INBOX" / "a.eml").unlink()
    proc.wake()
    proc.wait_for(lambda: message_count(proc) == 4, timeout=30, what="d.eml added")
    # a.eml's message is kept as an orphan for one pass, so a file moved to another folder
    # by hand keeps its message, and is swept on the next.
    proc.wake()
    proc.wait_for(
        lambda: {r["subject"] for r in rows(proc, "SELECT subject FROM Message")} ==
                {"Message 2", "Message 4", "Nested folder"},
        timeout=30, what="a.eml's message swept")
    index = json.loads((archive / "INBOX" / INDEX).read_text())
    assert index["messages"]["d.eml"]["uid"] == 3   # UIDs are never reused

    index["messages"]["b.eml"]["flags"] = 4          # \Flagged, without \Seen
    (archive / "INBOX" / INDEX).write_text(json.dumps(index))
    proc.wake()
    proc.wait_for(
        lambda: rows(proc, "SELECT unread, starred FROM Message WHERE subject = 'Message 2'")[0][:] == (1, 1),
        timeout=30, what="flags read from the index")


def test_removed_folder_removes_its_messages(proc, archive):
    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="initial ingest")
    for f in (archive / "Projects" / "2024").iterdir():
        f.unlink()
    (archive / "Projects" / "2024").rmdir()
    proc.wake()
    proc.wait_for(lambda: "Projects/2024" not in proc.db_folders(), timeout=30, what="folder removed")
    proc.wait_for(lambda: message_count(proc) == 2, timeout=30, what="its message removed")


def test_refuses_tasks_that_need_a_server(proc):
    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="initial ingest")
    message_id = rows(proc, "SELECT id FROM Message LIMIT 1")[0]["id"]
    thread_id = rows(proc, "SELECT threadId FROM Message LIMIT 1")[0]["threadId"]
    task_id = proc.queue_task({"__cls": "ChangeUnreadTask", "unread": True,
                               "messageIds": [message_id], "threadIds": [thread_id]})

    def task():
        r = rows(proc, "SELECT data FROM Task WHERE id = ?", task_id)
        return json.loads(r[0]["data"]) if r else None

    proc.wait_for(lambda: task() and task()["status"] == "complete", timeout=30, what="task refused")
    assert task()["error"]["key"] == "local-archive-unsupported"
    assert rows(proc, "SELECT unread FROM Message WHERE id = ?", message_id)[0]["unread"] == 0


def test_test_mode_creates_the_archive_directory(tmp_path):
    root = tmp_path / "new-archive"
    p = MailsyncProcess(local_account(root), tmp_path / "work")
    r = p.run_mode("test")
    out = json.loads(r.stdout.strip().splitlines()[-1])
    assert r.returncode == 0, r.stdout
    assert out["error"] is None
    assert out["account"]["provider"] == "local"
    assert root.is_dir()
    assert list(root.iterdir()) == []


def test_account_without_archive_path_is_rejected(tmp_path):
    account = local_account(tmp_path / "x")
    del account["settings"]["archive_path"]
    r = MailsyncProcess(account, tmp_path / "work").run_mode("test")
    assert r.returncode == 1
    assert "archive_path" in r.stdout


def test_reset_rebuilds_from_disk_and_never_touches_files(proc, archive):
    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="initial ingest")
    proc.stop()
    before = sorted(p.relative_to(archive).as_posix() for p in archive.rglob("*"))

    r = proc.run_mode("reset")
    assert r.returncode == 0, r.stdout
    assert message_count(proc) == 0
    assert sorted(p.relative_to(archive).as_posix() for p in archive.rglob("*")) == before

    proc.start()
    proc.wait_for(lambda: message_count(proc) == 3, timeout=30, what="re-ingested after reset")
    # The index survives a reset, so the same files keep the same UIDs.
    uids = {r["remoteUID"] for r in rows(proc, "SELECT remoteUID FROM MessageFolder")}
    assert uids == {1, 2}
