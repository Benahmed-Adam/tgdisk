# Contributing

Bug reports, ideas and pull requests are welcome, in English.

- **A bug or an idea:** open an [issue](https://github.com/Benahmed-Adam/tgdisk/issues/new/choose).
- **A question:** ask it in the [discussions](https://github.com/Benahmed-Adam/tgdisk/discussions).
- **A security problem:** do not open an issue, follow [SECURITY.md](SECURITY.md).
- **A large change:** open an issue first, so that nobody works for nothing. tgdisk only targets Windows, and [the scope of version 1](docs/design.md#scope-of-version-1) says what is left out on purpose.

## Getting started

The [README](README.md#building) lists the tools and the commands to build. [docs/design.md](docs/design.md) explains how the program works and why.

| Folder | Contents |
|---|---|
| `apps/` | The `tgdisk` command, the `tgdiskd` daemon, and `tgdiskw`, the icon and its window |
| `src/core/` | File system, uploads, maintenance. Knows neither WinFsp nor Telegram |
| `src/index/`, `src/meta/` | Local index (SQLite), and journal kept on Telegram |
| `src/codec/`, `src/cache/` | Block format, and cache of what was downloaded |
| `src/transport/` | Telegram, or a local folder in its place |
| `src/vfs/` | Disk shown in Explorer, with WinFsp |
| `packaging/` | Installer and uninstaller |

## Trying a change without a Telegram account

`--local-store` replaces Telegram with a folder. With a configuration of its own, nothing touches your real disks. In `C:\tgdisk-dev\config.toml`:

```toml
data_dir = "C:/tgdisk-dev/data"
cache_dir = "C:/tgdisk-dev/cache"
```

Then, from `build\windows\RelWithDebInfo`:

```powershell
.\tgdisk --config C:\tgdisk-dev\config.toml --local-store C:\tgdisk-dev\store create Test --size 1GB
.\tgdisk --config C:\tgdisk-dev\config.toml --local-store C:\tgdisk-dev\store mount
.\tgdisk --config C:\tgdisk-dev\config.toml --local-store C:\tgdisk-dev\store unmount
.\tgdiskw --config C:\tgdisk-dev\config.toml --local-store C:\tgdisk-dev\store
```

Try on the real service only by hand, with a dedicated account and your own `api_id`. The automatic tests never connect to Telegram.

## Tests

```powershell
ctest --preset windows
```

They take about a minute. Run them without administrator rights, otherwise the `daemon` test is skipped. GitHub runs the others on every pull request, then installs and uninstalls the result.

A bug fix comes with a test that fails without it, and a new behavior with a test that shows it.

## Rules of the code

- C++20, built without any warning. Follow the style of the file you are changing: 4 spaces, lines of 125 characters or so, comments that say why rather than what.
- **Never change what is already stored on Telegram:** the block header, the `tgfs1` caption, the journal records. Files already sent must stay readable. `tests/fixtures/block_v1.bin` checks it for the blocks.
- A change to the tables of the index needs a migration in `src/index/schema.hpp`.
- A closed file must survive a crash. Anything that touches writing must pass the `sudden_stop` tests.
- No new dependency without talking about it first. Changing `vcpkg.json` or `cmake/triplets` compiles TDLib again, which takes half an hour.
- A known limit gets a comment starting with `shortcut:`, which says when to go further.
- No personal data in the code, the tests or the logs you share: phone number, `api_hash`, session, channel identifiers.

## Pull requests

1. Fork the repository and create a branch from `main`.
2. Keep to one subject, and update the README or the design if the behavior changes.
3. Check that the tests pass, then open the pull request and explain why the change is needed.

It can be merged once the `build` check is green, the owner of the project has approved it and the review comments are resolved. A new commit cancels the approval given before.

Each pull request becomes a single commit on `main`, named after its title. Write the title like the existing commits: "Add the Windows installer". By contributing, you agree that your work is published under the [MIT license](LICENSE).
