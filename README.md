# tgdisk

[![CI](https://github.com/Benahmed-Adam/tgdisk/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Benahmed-Adam/tgdisk/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Benahmed-Adam/tgdisk)](https://github.com/Benahmed-Adam/tgdisk/releases/latest)
[![License: MIT](https://img.shields.io/github/license/Benahmed-Adam/tgdisk)](LICENSE)

Use private Telegram channels as disks in Windows Explorer. Create as many as you want, and choose the size of each one.

tgdisk is an unofficial project, not affiliated with Telegram.

tgdisk is not a backup: Telegram can close an account or change its limits. Use a dedicated Telegram account and keep another copy of your files. A disk is only encrypted if you choose it when you create it: otherwise Telegram, and anyone with access to the account, can read its files.

## Installing

Download `tgdisk-<version>-setup.exe` from the [latest release](https://github.com/Benahmed-Adam/tgdisk/releases/latest), or [build it](#building).

The installer works for the current user, on 64-bit Windows 10 (version 1903) or later. It adds the window, the `tgdisk` command, and the WinFsp driver if it is missing. Unless you untick them, it also starts tgdisk when you sign in to Windows and adds the command to the PATH. Its last page opens the window. Only WinFsp asks for administrator rights.

The installer is not signed: Windows SmartScreen may show a warning, and "More info" then lets you run it.

To uninstall, choose "Uninstall tgdisk" in the Start menu, or "tgdisk" among the apps in the Windows settings. It unmounts the disks, then removes the programs, the shortcuts, the PATH entry and the cache. It also asks whether to delete your settings, the Telegram session and the local data, in `%APPDATA%\tgdisk` and `%LOCALAPPDATA%\tgdisk`, and warns you if files have not been sent yet. By default they stay, for a later installation.

- Your files on Telegram are never touched.
- Deleting the session from the computer does not remove it from the account: end it in Telegram, under Settings > Devices.
- A `data_dir` or `cache_dir` that you moved elsewhere stays: delete it yourself.
- WinFsp stays, as other programs may use it. Remove it in the Windows settings.

## First use

1. Use a dedicated Telegram account, and keep another copy of your files.
2. Create an `api_id` with that account on <https://my.telegram.org>.
3. Open tgdisk from the Start menu and choose "Log in". It asks for everything needed in a console, as `tgdisk setup` does: the login, then the name, size and letter of the first disk, and a passphrase to encrypt it. It then mounts it.

The same thing in a terminal, step by step:

```powershell
tgdisk login                                    # asks for the api_id, phone number and code, then adds the existing disks
tgdisk create Videos --size 2TB                 # takes the first free letter
tgdisk create Documents --size 100GB --letter U:
tgdisk create Private --size 50GB --encrypt     # asks for a passphrase
tgdisk disks                                    # letter, name, space used and size of each disk
tgdisk set Documents --size 200GB               # or --letter
tgdisk delete Documents                         # for good, with all its files: asks for a confirmation
```

- Each disk has two private channels, "tgdisk Videos DATA" and "tgdisk Videos META". The name is in their title and the size in their description, so the account knows its disks.
- On another computer, or after losing the configuration, `tgdisk login` (or `tgdisk setup`) finds every disk of the account, with its size and its files. Each computer keeps its own drive letters. A size changed on one computer reaches the others the next time they mount.
- Only one computer writes to a disk: the last one that did. On the others it is read-only, until you run `tgdisk takeover` there. Let the first one finish sending, and unmount it, before you do. Reading from several is fine.
- The size is the limit you choose: nothing is reserved on Telegram. Units are those of Explorer, where 1 GB is 1,024 MB.
- `tgdisk delete` erases the two channels of a disk, and what this computer keeps of it, files never sent included. Nothing brings them back. Unmount the disks first. If it is interrupted, run it again. On the other computers that use the disk, run it too, to remove it from their configuration.
- To stop using a disk on one computer without deleting it, remove its `[[disks]]` section from the configuration. The next `tgdisk login` brings it back.

## Encrypted disks

Without its passphrase, nobody can read the files of an encrypted disk, or their names and folders.

- Choose the passphrase in the window, or with `tgdisk create --encrypt` or `tgdisk setup`. Each disk can have its own, or the same as the others.
- On another computer, "Log in" in the window, `tgdisk login` or `tgdisk setup` asks for it once. Windows then keeps the key for your user, and the disks mount without asking anything.
- If Windows can no longer give the key, for example after it was installed again, the disk is "Locked": choose "Unlock" in the window, or run `tgdisk unlock`, and type the passphrase or the recovery code.
- **Without the passphrase and the recovery code, and once no computer has the key any more, the files are lost.** Nobody can bring them back. The recovery code is shown once, when the disk is created: write it down.
- Choose several words that nobody would guess. Whoever has the Telegram account can try as many passphrases as they like.
- "Passphrase...", under "Change" in the window, or `tgdisk passphrase Private`, changes the passphrase, on a computer that has the key: it does not ask for the old one, which helps if you forgot it. Nothing is sent again, the recovery code stays the same, and the other computers have nothing to do. **It does not lock out someone who already opened the disk, or who knows the old passphrase and kept a copy of what was on Telegram:** in that case, create another disk and move the files there.
- Telegram still sees the name and size of the disk, and the number, size and date of the blocks.
- On this computer, the cache, the list of files and the files waiting to be sent are not encrypted. BitLocker can protect them.
- An existing disk cannot be encrypted: create another one, copy the files there, then delete the first one.
- Versions 0.3.0 and earlier refuse encrypted disks.

## The window

tgdisk stays next to the clock, often among the hidden icons, behind the `^` of the taskbar. Click its icon to open the window, or right-click it to open, mount or unmount the disks. The icon is gray while no disk is mounted, and it warns you when a disk has a problem.

- The window creates, changes and deletes disks, brings back deleted files, and frees up the space they take. It shows what is not on Telegram yet, and the space taken by the cache.
- "Take over" lets this computer write to a disk last used on another one. It is available while the disk is mounted read-only for this reason.
- It runs the `tgdisk` command for you: use either one, or both.
- Changing a disk unmounts them all for a moment. Close the files open on them first.
- Closing the window leaves the icon. "Exit", in the menu of the icon, leaves the disks mounted.
- To stop tgdisk from starting with Windows, turn it off in the Windows settings, under Apps > Startup.

## Files

```powershell
tgdisk put holiday.mp4 /Trips/ --disk Videos    # --disk is only needed when there are several
tgdisk ls /Trips --disk Videos
tgdisk get /Trips/holiday.mp4 copy.mp4 --disk Videos
tgdisk rebuild --disk Videos                    # lost index, or files sent from another computer
tgdisk verify --disk Videos                     # are all the files complete on Telegram? --deep also downloads and checks them
tgdisk restore --disk Videos                    # lists the deleted files that can come back
tgdisk restore /Trips/holiday.mp4 --disk Videos # brings back a file, or a folder; / for everything
tgdisk gc --disk Videos --dry-run               # what deleted or replaced more than 7 days ago can be erased from Telegram
tgdisk takeover --disk Videos                   # lets this computer write to a disk last used on another one
tgdisk bench /Trips/holiday.mp4 --disk Videos   # throughput and seek latency, on a file of at least 100 MB
```

## The disks in Explorer

```powershell
tgdisk mount      # starts the tgdiskd daemon and mounts every disk
tgdisk status     # connection, disks, files waiting to be sent, and cache
tgdisk unmount    # unmounts the disks and stops the daemon
```

- **A copy finished in Explorer is not on Telegram yet.** The file first stays on this computer, in `%LOCALAPPDATA%\tgdisk\data`, and leaves in the background 5 seconds after it is closed. `tgdisk status` shows what is still waiting. If you unmount or turn off the computer, sending resumes at the next mount. Never delete that folder while files are waiting. If the index of a disk (`index.db`) is lost, the files that were waiting lose their names, not their contents: they are put aside next to it, in a `staging-lost-…` folder.
- Up to 50 GB can wait, and 5 GB always stay free on the computer. Beyond that, copies are refused with "not enough space": wait for the uploads, or change `[staging]` in the configuration.
- Deleting is immediate, without the recycle bin. `tgdisk restore` brings a file back, without sending it again, until `tgdisk gc` erases its contents from Telegram. Nothing is overwritten: if another file took its place, it comes back with "(recovered)" in its name. Files never sent, empty files and empty folders do not come back, and only the last file deleted at each path is offered.
- Changing one byte of a large file sends up to 256 MB again, and may download as much: Telegram cannot change part of a document. Only the parts touched take room on the computer.
- Attributes, creation dates and permissions are not kept, only the modification date.
- After a crash or a power cut, closed files are all there. One that was being changed gets its previous version back, next to a "(recovered)" copy of the new one; a new file whose copy had not finished is removed. A normal unmount also keeps the new files that programs still have open, with "(recovered)" in the name of those whose copy had not finished.
- Run `tgdisk mount` without administrator rights, otherwise Explorer would not see the disks.
- While the disks are mounted, the commands that use the index or the account are refused: run `tgdisk unmount` first. `ls` and `disks` remain possible.
- The disks mount even without a network. Folders and contents already in the cache stay readable, the rest gives an error after 30 s.
- If a disk cannot be mounted, because its letter is taken for example, the others are. `tgdisk status` gives the reason.
- To make thumbnails, Explorer downloads the images shown in full, and several MB of each video. Windows then keeps the thumbnails, so this normally happens once on each computer. The "Details" view downloads less: about 1 MB for a photo, 1 to 2 MB for a video. Windows cannot turn thumbnails off for a single disk: choose that view, or tick "Always show icons, never thumbnails" in the folder options, which applies to all drives.
- Daemon log: `%LOCALAPPDATA%\tgdisk\data\tgdiskd.log`. It records every Telegram read longer than 3 s, with the step that took the time.

WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos: <https://github.com/winfsp/winfsp>

## Status

| Milestone | Contents | State |
|---|---|---|
| 1 | `login`, `create`, `put`, `get`, `ls`, `rebuild` | Done. On the real service, a 2.3 GB file uploaded and then downloaded after a `rebuild` has an identical hash |
| 2 | `bench` | Done, target met in every measurement, over Wi-Fi with a 2.3 GB file. The last three: 67 to 69 Mbit/s sequential, 95% of seeks under 0.52 to 0.82 s, and under 0.96 to 1.76 s during a sequential read (2.2 s at most) |
| 3 | `tgdiskd` daemon, read-only disks | Done. The disk shows up in Explorer, refuses every write, reads at 52 Mbit/s; text files and videos open with a double-click. A 5-minute video resumes 0.7 to 1.9 s after a seek. One sequential read stalled for 15 s, once; the cause is unknown and it was not reproduced |
| 4 | Copying, replacing, renaming and deleting in Explorer, `verify`, `gc`, `takeover` | Done. On the real service, a 300 MB file left in 55 s and read back identical in 46 s; files renamed, moved, replaced, changed and deleted, and uploads interrupted by `unmount` that resumed at the next mount. Killing the process at each step of a write is tested with a local folder in place of Telegram |
| 5 | Changing part of a large file without downloading all of it | Done. On the real service, changing 5 bytes of a 300 MB file takes 1.6 s, then one block of two is completed and sent in 98 s, and the file read back is identical. With a local folder in place of Telegram, Notepad, Word, Excel and VS Code change their files, also without a network. Not tried with LibreOffice |

## Building

You need CMake 3.25, the Visual Studio Build Tools, which include vcpkg, and [WinFsp](https://github.com/winfsp/winfsp/releases/latest) installed with "Core" and "Developer". The first configuration also compiles the dependencies, TDLib among them: allow half an hour. Set `VCPKG_MAX_CONCURRENCY=4` if memory runs short.

```powershell
$env:VCPKG_ROOT = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\vcpkg"
cmake --preset windows
cmake --build --preset windows
ctest --preset windows
```

`tgdisk.exe`, `tgdiskd.exe` and `tgdiskw.exe`, the window, are then in `build/windows/RelWithDebInfo`.

`packaging\windows\build-installer.ps1` then makes the installer in `build/installer`, with [Inno Setup](https://jrsoftware.org/isdl.php). GitHub does it on every push, installs it and uninstalls it. Pushing a tag such as `v0.1.0`, equal to the version in `CMakeLists.txt`, publishes the release.

`--local-store <folder>` replaces Telegram with a folder, to try things without an account. Add `--config <file>` with another `data_dir` to leave the real index alone. The configuration is `%APPDATA%\tgdisk\config.toml`; its settings are described in [config/tgdisk.example.toml](config/tgdisk.example.toml).

The design is described in [docs/design.md](docs/design.md).

The session folder gives access to the Telegram account. It stays in the user's data folder, outside the repository.

## Contributing

Bug reports, ideas and pull requests are welcome: [CONTRIBUTING.md](CONTRIBUTING.md) explains how to start, and how to try a change without a Telegram account. For a security problem, follow [SECURITY.md](SECURITY.md).

## License

[MIT](LICENSE)
