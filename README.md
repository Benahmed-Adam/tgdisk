# tgdisk

Use private Telegram channels as a disk in Windows Explorer.

tgdisk is not a backup: Telegram can close an account or change its limits. Use a dedicated Telegram account and keep another copy of your files. Files are **not encrypted**: Telegram, and anyone with access to the account, can read them.

## Status

| Milestone | Contents | State |
|---|---|---|
| 1 | `login`, `init`, `put`, `get`, `ls`, `rebuild` | Done. On the real service, a 2.3 GB file uploaded and then downloaded after a `rebuild` has an identical hash |
| 2 | `bench` | Done, target met in every measurement, over Wi-Fi with a 2.3 GB file. The last three: 67 to 69 Mbit/s sequential, 95% of seeks under 0.52 to 0.82 s, and under 0.96 to 1.76 s during a sequential read (2.2 s at most) |
| 3 | `tgdiskd` daemon, read-only disk | Done. The disk shows up in Explorer, refuses every write, reads at 52 Mbit/s; text files and videos open with a double-click. A 5-minute video resumes 0.7 to 1.9 s after a seek. One sequential read stalled for 15 s, once; the cause is unknown and it was not reproduced |
| 4 to 6 | Writing from Explorer, persistent staging, `verify`, `gc`, `takeover` | To do |

## First use

1. Use a dedicated Telegram account, and keep another copy of your files.
2. Create an `api_id` with that account on <https://my.telegram.org>.
3. `tgdisk login` asks for the `api_id`, the phone number and the code received, then saves the session.
4. `tgdisk init` creates the private channels "tgdisk DATA" and "tgdisk META", or finds those of the account.

```powershell
tgdisk put holiday.mp4 /Videos/
tgdisk ls /Videos
tgdisk get /Videos/holiday.mp4 copy.mp4
tgdisk rebuild        # lost index, or account used from another machine
tgdisk bench /Videos/holiday.mp4    # throughput and seek latency, on a file of at least 100 MB
```

## The disk

It needs [WinFsp](https://github.com/winfsp/winfsp/releases/latest), with "Core" only.

```powershell
tgdisk mount      # starts the tgdiskd daemon and mounts T:, read-only
tgdisk status     # connection and cache
tgdisk unmount    # unmounts and stops the daemon
```

- Run `tgdisk mount` without administrator rights, otherwise Explorer would not see the disk.
- While the disk is mounted, `put`, `get`, `rebuild`, `bench`, `login` and `init` are refused: a single command uses the index at a time. `ls` remains possible.
- The disk mounts even without a network. Folders and contents already in the cache stay readable, the rest gives an error after 30 s.
- Thumbnails force Explorer to download the beginning of every image or video shown. Windows cannot turn them off for a single disk: choose the "Details" view, or tick "Always show icons, never thumbnails" in the folder options, which applies to all drives.
- Daemon log: `%LOCALAPPDATA%\tgdisk\data\tgdiskd.log`. It records every Telegram read longer than 3 s, with the step that took the time.

WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos: <https://github.com/winfsp/winfsp>

## Building

You need CMake 3.25, the Visual Studio Build Tools, which include vcpkg, and [WinFsp](https://github.com/winfsp/winfsp/releases/latest) installed with "Core" and "Developer". The first configuration also compiles the dependencies, TDLib among them: allow half an hour. Set `VCPKG_MAX_CONCURRENCY=4` if memory runs short.

```powershell
$env:VCPKG_ROOT = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\vcpkg"
cmake --preset windows
cmake --build --preset windows
ctest --preset windows
```

`tgdisk.exe` and `tgdiskd.exe` are then in `build/windows/RelWithDebInfo`.

`--local-store <folder>` replaces Telegram with a folder, to try things without an account. Add `--config <file>` with another `data_dir` to leave the real index alone. The settings are described in [config/tgdisk.example.toml](config/tgdisk.example.toml).

The session folder gives access to the Telegram account. It stays in the user's data folder, outside the repository.

## License

[MIT](LICENSE)
