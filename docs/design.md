# tgdisk design

Translated from the original design of December 31, 2026, and updated: Windows only, several disks. What is already written and measured is in the [README](../README.md); this page also describes what is planned.

## Overview

tgdisk shows private Telegram channels as disks in Windows Explorer. Files are opened, copied, renamed and edited with the usual applications. Behind them, a C++ daemon cuts the files into blocks, sends them to Telegram and reads back the ranges requested.

Two uses are targeted: reading large files without downloading them whole, and editing everyday documents with a double-click. It must be possible to move freely through an 8 GB video, and to save a text file from Notepad.

tgdisk does not replace a backup. Telegram can close an account or change its limits, so every important file must exist elsewhere.

Values marked "default" are starting points.

### Scope of version 1

| Topic | In v1 | Out of v1 |
|---|---|---|
| System | Windows | Linux, macOS, mobile |
| Access | Disks in Explorer, each with its own size | Status icons on files |
| Writing | Creation, replacement and in-place modification | Publishing a file that is still open |
| Machines | One writer at a time, handed over with `tgdisk takeover` | Several simultaneous writers |
| Encryption | Chosen for each disk when it is created, with a passphrase that can change | Encrypting an existing disk |
| Small files | One block per file | Grouping into packs |
| Storage | Telegram, and a local folder for tests | S3 or other |

### Vocabulary

| Term | Meaning |
|---|---|
| Block | Piece of a file of 256 MiB at most, sent as a document in a message |
| Frame | 1 MiB slice of a block, the smallest unit read, checked and cached |
| Generation | Complete and immutable version of the contents of a file |
| DATA | Private channel that holds the blocks of a disk |
| META | Private channel that holds the journal and checkpoints of a disk |
| Staging | Persistent local area where writes wait to be sent |

## Architecture

One daemon, `tgdiskd`, serves every disk. A TDLib session can only be opened by one process, so the disks share it. Everything else belongs to a single disk: its two channels, its index, its cache folder and its staging. A disk that cannot be mounted does not prevent the others from working.

The transport is an interface: one version writes to Telegram, the other to a local folder, to test without a network. The core, `FileSystemCore`, knows no WinFsp type and returns its own errors, which the adapter converts to `NTSTATUS`.

### Disks and sizes

Each disk has a name, which is also its volume label, a drive letter and a size. The size is a limit chosen by the user, not space reserved on Telegram. Explorer shows it as the capacity of the disk, and the rest after the files stored as free space. A file that does not fit is refused. The size can be changed at any time, but not below what the disk already holds.

The channels are called `tgdisk <name> DATA` and `tgdisk <name> META`. The description of both ends with a line such as `Size: 2TiB`. These two texts are the reference for the name and the size: the configuration of a computer is a copy of them, refreshed at each login and each time the disks are mounted. Drive letters stay local, because a letter may be free on one computer and taken on another.

A new computer therefore finds every disk of the account when it logs in. Only channels created by the account itself are accepted, because anyone can add it to a channel with the same title. If the size line was erased by hand, the disk keeps the size known locally; a computer that does not know it asks for `tgdisk create <name> --size`.

### Reading a range

1. The disk looks up the current generation of the file in the index.
2. It converts the requested position into block and frame numbers.
3. The cache returns the frames already present. A missing frame requested by several readers is only downloaded once.
4. The transport downloads the missing frames, whose hash is checked before they enter the cache.
5. If the read is sequential, the next frames are requested at low priority.

### Writing a file

1. The data goes to the staging. For an existing file, tgdisk prepares a working copy; what was there before is not touched until the new contents are complete. That copy only holds the frames that change; the others still come from the blocks of the older version. Writing to part of a frame first downloads that frame, a whole frame or an append downloads nothing.
2. Once the file is closed and has gone 5 seconds without a write (default), its size and hashes are computed. The generation becomes `STAGED`.
3. The transport sends the new or modified blocks to DATA and records their `message_id` in SQLite.
4. When all the blocks are confirmed, a journal segment is published to META.
5. The generation becomes `PUBLISHED` and its staging is deleted. Not before: a computer that takes over may erase the blocks META does not know, with `tgdisk gc`.

A copy finished in Explorer is therefore not necessarily a copy sent. `tgdisk status` shows what is still waiting.

## Block format

A block contains up to 256 frames, followed by a hash table and a 96-byte footer. A full block weighs 256 MiB + 8,288 bytes.

```text
+---------+---------+-----+-----------+--------------+--------+
| frame 0 | frame 1 | ... | frame n-1 | hash table   | footer |
| 1 MiB   | 1 MiB   |     | <= 1 MiB  | n x 32 bytes | 96 B   |
+---------+---------+-----+-----------+--------------+--------+
```

The metadata is at the end so that each frame starts on a multiple of 1 MiB. Telegram refuses requests that straddle two 1 MiB windows, and a header at the beginning would shift everything.

### Block footer, version 1

Integers are little-endian.

| Position | Size (bytes) | Field | Contents |
|---|---|---|---|
| 0 | 16 | `file_id` | UUID of the file |
| 16 | 8 | `generation` | Generation number |
| 24 | 4 | `block_index` | Rank of the block in the file |
| 28 | 4 | `block_count` | Total number of blocks |
| 32 | 4 | `frame_size` | Size of a stored frame, 1,048,576 |
| 36 | 4 | `frame_count` | Number of frames in the block |
| 40 | 8 | `data_size` | Useful bytes of the block |
| 48 | 2 | `version` | 1 |
| 50 | 1 | `cipher` | 0 = none |
| 51 | 1 | `hash_algo` | 1 = BLAKE3 |
| 52 | 4 | reserved | 0 |
| 56 | 32 | `footer_hash` | BLAKE3 of the hash table and of bytes 0 to 55 of the footer |
| 88 | 4 | `footer_size` | 96 |
| 92 | 4 | `magic` | `TGFB` |

A reader starts from the last 8 bytes: they give the size of the footer, so a future version can lengthen it.

A new generation reuses the unchanged blocks of the previous one. `generation` and `block_count` therefore describe the file when the block was created. The exact composition of a generation is in META.

### Computing a position

```text
block_payload = 256 * frame_payload
block_index   = offset / block_payload
frame_index   = (offset % block_payload) / frame_payload
frame_offset  = (offset % block_payload) % frame_payload
```

`frame_payload` is 1 MiB, encrypted or not.

### Block of an encrypted disk

The block above is built first, then encrypted as it leaves. The frames keep their place and size. The hash table and the footer, `cipher` included, are sealed together, which adds 32 bytes.

```text
+------------------+------+------------------------------------+-----+
| frames           | salt | hash table and footer              | tag |
| AES-256-CTR      | 16 B | AES-256-GCM                        | 16 B|
+------------------+------+------------------------------------+-----+
```

Each frame is checked with its hash, which comes from the sealed table. No tag is needed for each frame, and a seek downloads nothing more.

### Message on DATA

The document is called `<block_uid>.bin` and its caption contains `tgfs1 <block_uid>`. This random 128-bit identifier makes it possible to find an upload whose confirmation was lost. No file name or path appears on DATA.

`tgfs1` and `TGFB` come from the first name of the project. They are part of the stored format and do not change, otherwise the files already sent would become unreadable.

## Index and journal

SQLite is the reference while running, META is the reference after losing the computer. Everything that is `PUBLISHED` can be rebuilt from META alone. The schema is in [schema.hpp](../src/index/schema.hpp).

Names are compared in Unicode NFC, without regard to case, so `Notes.txt` and `notes.txt` cannot coexist in a folder. The names Windows forbids are refused.

### META journal

Each operation that changes the published tree adds a record to the journal, in the same SQLite transaction as the change. The records are grouped into JSON Lines segments.

```json
{"seq":412,"prev":"9f2c…","writer":"b7e1…","op":"publish","path":"/films/a.mkv","file_id":"…","gen":3,"size":8589934592,"blocks":[{"uid":"…","msg":1287,"size":268435456}]}
```

The operations are `mkdir`, `publish`, `rename`, `setattr`, `delete` and `purge`. `prev` contains the hash of the previous record, which reveals a missing or modified segment.

On an encrypted disk, each segment is sealed whole. The first message of META, `000000000000-key.jsonl`, is the key of the disk locked by the passphrase. A version of tgdisk that does not know encryption cannot read this journal: it stops before sending anything.

A checkpoint repeats all the segments published before it in a single message, `<last seq>.checkpoint`. Reading the journal one segment at a time takes one download for each, and thousands of them on a disk used for long. The daemon adds a checkpoint when no file is ready to leave and at least 100 segments were published since the last one, or 2% of the number of operations on a large disk.

A checkpoint holds the same records as the segments, in the same order, so the `prev` chain protects both, and the index is built by the same code. The design first planned a copy of the database: it would have tied META to a version of its schema. Nothing is removed from the journal, which stays the reference. Versions 0.5.0 and earlier ignore checkpoints.

### Rebuilding

1. Replay the last checkpoint of META.
2. Replay the following segments in `seq` order, checking the `prev` chain. The last segment the checkpoint repeats is read too, and must be identical. If there is no checkpoint, or if anything does not match, the whole journal is replayed from the beginning.
3. Go through DATA to report missing or orphan blocks.
4. Recover the missing frame hashes from the footer of the blocks, at the first read.

Files not sent yet keep their names if the old index can be read. A version whose blocks were sent, but whose segment was not published, becomes the next version of the file, from its staging and without sending again the blocks DATA still has; if another computer has changed the file too, it is sent as `name (recovered).ext`. If `index.db` is lost, nothing tells these names any more. Before the new index learns anything, at the rebuild, at the next mount or at the next command, what the staging contains is put aside in a `staging-lost-…` folder next to it. Only `tgdisk delete` erases that folder.

### Sudden stop during a write

| Moment of the stop | State at restart | Recovery |
|---|---|---|
| While a new file is written | Staged file not closed | Kept with what was written to it. If its size was announced and not reached, as in the middle of a copy by Explorer, it is cut there and kept as `name (recovered).ext`. NTFS tells where the contents end; on a drive that does not, the file is kept whole under that name |
| During a modification | Working copy not closed | Back to the previous version, copy kept as `name (recovered).ext` if something was written. It is a file of its own: all its blocks are sent, even those that did not change |
| While a block is being sent | Block without `message_id` | The whole block is sent again |
| Block sent, confirmation lost | Message on DATA, unknown to the index | `block_uid` is looked up in recent messages, then attached |
| All blocks sent, segment not published | `UPLOADING` generation | The pending segment is published |
| Segment published, local state not updated | META ahead of SQLite | The segment is replayed, without effect if already applied |

### Deletion and cleaning

A deletion removes the entry from the tree and makes the generation `OBSOLETE`. A block is erased from DATA after 7 days (default), when no kept generation uses it any more and the `purge` record is published. An orphan waits for the same time. `tgdisk gc` does it, never the daemon.

Until then, `tgdisk restore` publishes the last generation of a deleted file again, as a new generation made of the same blocks: nothing is sent but the journal record, an ordinary `publish`. The index does not keep the path of a deleted file, which is read from the record that removed it. A path taken since is never overwritten.

An orphan may belong to another computer, stopped before it could publish a file. That computer still has the contents: when it takes over again, it checks which of its blocks are left, and sends the others again. As long as nothing was published on a disk, no computer has taken it over, and `tgdisk gc` erases nothing.

`tgdisk delete` removes a whole disk, after the word "delete" has been typed. It first checks that the two channels have the title of this disk, since their identifiers come from a file that can be changed by hand. It then deletes DATA, META, the local folders and, last, the section of the configuration: after an interruption, the same command finishes the work.

## Telegram transport

tgdisk uses TDLib with a dedicated user account. The public Bot API is too limited for 256 MiB blocks.

| Limit | Value | Consequence |
|---|---|---|
| File sent by a free account | 2 GB | 256 MiB block, wide margin |
| Download through the public Bot API | 20 MB | Ruled out |
| Range read per request | Within one 1 MB window | Aligned frames |
| Parts of an unfinished upload | Kept from a few minutes to a few hours | Resumed by whole block |
| Throughput of a free account | Slowed down after tens of GB | The delay of `FLOOD_PREMIUM_WAIT` is respected |

Requests are served in this order: read requested by an application, META journal, prefetching, upload of blocks, cleaning. A minimum share of the throughput stays reserved for uploads, so that a long read does not block them.

| Error | Reaction |
|---|---|
| `FLOOD_WAIT_X`, `FLOOD_PREMIUM_WAIT_X` | Wait X seconds, without another attempt in between |
| Contents of a waiting file impossible to read | Show its name, retry it with an increasing delay, and send the others meanwhile. It can still be deleted, renamed or saved again |
| Expired file reference | Reload the message, then retry the read |
| Network loss | Retry with an increasing delay and a random share |
| No answer for 10 s, and no progress of the download | Reopen the connections. TDLib alone only notices a connection that died in silence after about 60 s, more than the 30 s a read may take |
| Wrong frame hash | Discard the frame, download it once more, then report a read error |
| Revoked session or closed account | Stop uploads, keep the staging, mount read-only |

- The index stores the `message_id`, because TDLib's local file identifiers are not stable from one session to the next.
- TDLib downloads one range of a file at a time, and starts each one slowly, which costs about 0.3 s. A read that follows the running one therefore extends it instead of starting another. A more urgent read elsewhere in the file shortens it, down to what is already on its way: abandoned data makes TDLib drop its connection.
- For the same reason, a block of 8 MiB or less is downloaded whole at the first read, with its hash table if the index does not know it yet: most programs read such a file to the end. Requests get smaller when they take more than 10 seconds, because a read fails after 30.
- When a program has begun three files of a folder in the order of their names, the next 8 files are requested in advance, if they are 8 MiB or less and up to the window of the reading ahead. For small files, most of the time goes in waiting for an answer, and several files can wait together.
- TDLib keeps its own copies of the files it downloads. They are deleted once cached, otherwise the computer would fill up twice.
- The client must use its own `api_id`, which each user creates. Its title cannot contain "Telegram" without "Unofficial" in front (API terms).

## The disk in Explorer

tgdisk runs in the session of the user, never as administrator: a disk mounted by an administrator process is invisible in the ordinary Explorer, and conversely an application started as administrator does not see the disks. Installing the WinFsp driver does need administrator rights, daily use does not.

| Operation | Behavior in v1 |
|---|---|
| Browse a folder, read properties | Answered by SQLite, without the network |
| Open and read | From the working copy, the cache or Telegram |
| Create, write, extend, truncate | Local write at any position |
| Rename or move | Atomic in the index, can replace a file |
| Delete | Removed from the tree, blocks erased later |
| Lock a file | Windows sharing modes |
| `FlushFileBuffers` | Data durable on the computer, not yet on Telegram |
| Permissions per file, owners | Not managed, access reserved for the user of the session |
| Alternate streams, extended attributes, links | Not supported |

### Editing with a double-click

1. The double-click opens the file. tgdisk downloads the frames missing from the cache while the application waits.
2. On saving, the first write creates a working copy in the staging. The unmodified parts still come from the old generation.
3. The saved version is visible at once to all applications.
4. After the file is closed and 5 seconds of calm, tgdisk creates a generation. Several Ctrl+S in a row therefore only cause one upload.
5. The modified blocks are completed if needed, then sent. The others are reused without being read. What was just sent enters the cache, so that the file still opens without a network; a file of several blocks copied or replaced whole does not, it would push everything else out.

WinFsp asks for operations to be accepted until `Close`, which follows `Cleanup`. A late write reopens the working copy and creates one more generation.

Some applications write into the original file. Others, like Word, create a temporary file and rename it over the old one. Both must work, and the 5-second delay avoids sending most temporary files.

Telegram does not allow part of a document to be changed. The smallest upload is therefore a whole block, limited to the size of the file: one byte changed in an 8 GB file costs up to 256 MiB in each direction.

Databases, virtual machines, Git repositories and projects being compiled do not belong on tgdisk: their files stay open, or come by the thousand with one message each.

## Cache and staging

| Area | Default limit | When it is full |
|---|---|---|
| Read cache, shared equally between the disks | 20 GiB | The least recently read frames are deleted |
| Staging and working copies | 50 GiB | New writes are refused |

tgdisk also keeps 5 GiB free on the computer (default). The cache can be deleted without losing anything, the staging cannot.

Prefetching starts after three frames read in order. It requests 4 frames ahead, then doubles up to 32, and falls back to zero after a seek.

## Starting and stopping

1. Take a lock to prevent a second daemon.
2. For each disk, open SQLite, check its integrity and mount.
3. Connect to Telegram in the background and catch up with META.

The disks mount even without a network. The tree and the cached frames stay readable, the rest gives a read error after 30 seconds. On stopping, tgdisk finishes local writes and unmounts, without waiting for uploads, which resume at the next start.

The files that programs still have open are then treated as after a sudden stop, since nothing else holds what was written to them. Those that Windows deletes once closed are not kept. When Windows shuts down, it ends the daemon after the other programs, which have then closed their files.

The installer offers to start tgdisk when the user signs in, with a shortcut in the Startup folder. It opens the icon, which mounts the disks. A Windows service is ruled out, because it runs outside the session of the user.

## Icon and window

`tgdiskw` shows an icon next to the clock and a window. It contains no logic of its own about the disks: every change runs `tgdisk.exe`, whose checks and tests then apply, and what it shows comes from the configuration, the index and the answer of the daemon to `status`. Commands refused while the disks are mounted are surrounded by `unmount` and `mount`, even if they fail. The login stays in a console, the only place where the codes and passwords of Telegram are typed. The passphrase of a disk is typed in the window, and goes to `tgdisk.exe` through its input, never on its command line. The recovery code comes back in its output: the window takes it out before showing any message, and waits until the user has written it down.

## Commands

| Command | Effect | Milestone |
|---|---|---|
| `tgdisk setup` | Guided login, creation of a disk and mounting | |
| `tgdisk login` | Logs the dedicated account in, and adds the disks it already has | 1 |
| `tgdisk create`, `set`, `disks`, `delete` | Creates, changes, lists and deletes the disks | |
| `tgdisk unlock` | Asks again for the passphrase of an encrypted disk whose key is no longer on this computer | |
| `tgdisk passphrase` | Changes the passphrase of an encrypted disk | |
| `tgdisk put`, `get`, `ls` | Uploads, downloads and lists, without mounting | 1 |
| `tgdisk rebuild` | Rebuilds the index from META | 1 |
| `tgdisk bench` | Measures throughput and seek latency | 2 |
| `tgdisk mount`, `unmount`, `status` | Mounts or unmounts the disks, shows their state | 3 |
| `tgdisk verify [--deep]` | Checks that the blocks are present, and their contents with `--deep` | 4 |
| `tgdisk gc [--dry-run]` | Erases expired generations and orphans | 4 |
| `tgdisk restore [paths]` | Lists the deleted files that can come back, or brings some back | |
| `tgdisk takeover` | Gives this computer the right to write | 4 |

The journal contains the identifier of the machine that writes. If the last segment comes from another machine, tgdisk mounts read-only until a `tgdisk takeover`. This rule avoids a mistake, but does not protect against two daemons active at the same moment.

The settings are described in [tgdisk.example.toml](../config/tgdisk.example.toml). Secrets are never in the configuration.

## Security

A disk that is not encrypted does not protect the confidentiality of files. Telegram, and anyone with access to the account or the channels, can read their contents, and META contains the names and the tree. Identity documents, passwords and private keys belong on an encrypted disk.

The session folder gives access to the Telegram account. Its permissions reserve it for the user, it stays out of the Git repository and never appears in the logs.

The folder of each disk, the cache and the log of the daemon are reserved for the user too, even when `data_dir` and `cache_dir` are moved to a place every account of the computer can read. tgdisk does not change the rights of `data_dir` and `cache_dir` themselves, which may hold something else.

Hashes detect accidental corruption. On a disk that is not encrypted, they do not prevent a person who controls the channel from replacing a block and its journal.

### Encrypted disks

Each disk has a random 256-bit key. Every other key is derived from it with keyed BLAKE3:

| Use | Derived from | Cipher |
|---|---|---|
| Frames of a block | `frames`, `block_uid` | AES-256-CTR, counter = position in the block / 16 |
| Hash table and footer | `trailer`, a random salt, `block_uid` | AES-256-GCM |
| Journal segment | `journal`, a random salt | AES-256-GCM |

- A `block_uid` is random, and its frames never change. If an interrupted upload is sent again under the same identifier, the frames are identical; the footer may differ, but its salt does too. A key stream therefore never covers two different texts.
- `block_uid` is part of the key and comes from the sealed journal: a block put in the place of another is refused.
- The design first planned XChaCha20-Poly1305 with a tag inside each frame. The keys used once make its long nonce useless, AES is several times faster on the processors that have instructions for it, and frames of 1 MiB exactly keep every position unchanged. OpenSSL, already there for TDLib, provides it.
- The key record holds the key, sealed by another one that Argon2id (256 MiB, 3 passes) derives from the passphrase. The recovery code is the key itself, with a checksum. So that the daemon can start alone, each computer keeps the key in `disks/<name>/key`, encrypted by Windows for the user (DPAPI).
- Changing the passphrase locks the same key again and edits the first message of META, which keeps its place. Telegram replaces it all at once: after an interruption, either the old passphrase or the new one opens the disk. The blocks, the journal, the recovery code and the keys saved on the computers do not change, so a person who already has the key keeps it.
- What stays visible: the name and size of the disk, the number, size and date of the blocks and segments.
- What stays possible for a person who controls the channels: erasing, and hiding the last operations from a computer that did not know them yet.
- The index, the cache and the staging are not encrypted on the computer.

## Tests

Most tests go through the local store and run without a Telegram account. Tests with the real service are run by hand, on separate channels.

| Type | What is checked |
|---|---|
| Format | Files of 0 bytes, 1 byte, 1 MiB, 256 MiB and one byte on either side of these two limits |
| Corruption | One byte changed in a frame, the table or the footer is detected |
| Encryption | Nothing readable on the channels, one byte changed or two blocks swapped are refused, and the format agrees with an independent implementation |
| Reading | Random ranges are identical to those of the source file |
| Disks | Each disk has its own files and letter, its size is shown and enforced |
| Transport | Imposed waits, cuts, lost answers, expired references |
| Rebuilding | The tree obtained after deleting the index is identical to the original |
| Modification | Random writes, truncations and appends give the same file as on a local disk, and only the blocks touched are sent again |
| Sudden stop | Process killed at each step of a write and at random moments, then recovery without losing a closed file |
| Applications | By hand on a local folder: Notepad, Word, Excel and VS Code change a file without a network, and it is identical once sent and read back. LibreOffice is still to be tried |

## Milestones

1. **Command line.** A file of more than 2 GB is sent, then recovered after `rebuild`, with an identical hash.
2. **Measurements.** `tgdisk bench` gives the sustained throughput and the latency of a random seek. The project goes on if 95% of seeks take less than 2 seconds and the throughput exceeds 20 Mbit/s.
3. **Read-only.** The disk appears in Explorer, a video can be browsed and a text file opens with a double-click.
4. **Creation and replacement.** Files can be copied, renamed and deleted, and the sudden stop tests pass.
5. **In-place modification.** The application tests pass, offline included for a cached file.
6. **First public release**, with the installer. It can come as soon as milestone 4 is reached.
7. **Encryption**, chosen for each disk.
8. **Later.** Packs of small files.
