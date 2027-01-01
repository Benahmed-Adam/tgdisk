# Security

## Reporting a vulnerability

Please do not open a public issue. Use the [private report form](https://github.com/Benahmed-Adam/tgdisk/security/advisories/new): only the maintainer sees it. Describe what an attacker could do, and how to reproduce it. Never attach your session folder, your `api_hash` or your phone number.

tgdisk is a personal project, maintained in spare time: you will get an answer as soon as possible, without a guaranteed delay. Only the [latest release](https://github.com/Benahmed-Adam/tgdisk/releases/latest) gets fixes.

## What to know

- Files are **not encrypted**. Telegram, and anyone with access to the account, can read them. This is a known limit, not a vulnerability.
- The session folder, in `%LOCALAPPDATA%\tgdisk\data\session`, gives access to the Telegram account. Its permissions reserve it for the current user.
- The installer is not signed. Each release comes with a `SHA256SUMS.txt` file, to check what you downloaded.
