# Developer Tools Updater

A small Windows 11 x64 program that installs a set of tray tools for two Windows accounts on one PC, starts them with Windows, puts their icons next to the clock, and keeps them up to date from this repository.

Tools: Account Switcher, Power Profile Tray, Notification Pipe, Windows Messages Pipe.

## Set up

1. Run `DevToolsUpdater.exe`.
2. Choose the two accounts and tick the tools you want, then choose **Install**.
3. Windows asks for administrator approval. You do this once; updates install by themselves.

The tools go into `C:\Program Files`, one folder each, so both accounts can run them. An account that is signed in gets them right away, otherwise at its next sign-in. Account Switcher is set up for the same two accounts. Older copies of a tool that are running are closed and replaced; their files are left where they are.

Open `DevToolsUpdater.exe` again to see versions and the last check, to check now, or to change the accounts or the ticks. Unticking a tool removes it without a new approval; for Account Switcher that also turns off one-click switching.

**Changing the accounts**, here or in Account Switcher's settings, moves the tools: they start in the account that joined, and stop and no longer start in the one that left. Files and tool settings in that account stay. If it is signed out, a tool may still start once for a few seconds at its next sign-in. This needs administrator approval, because the pair decides which account can be opened without a password. Both programs use the same stored pair, in `HKEY_LOCAL_MACHINE\Software\AccountSwitcher`.

**Remove updater** leaves the ticked tools in place. To remove them too, untick them first.

The .exe isn't code-signed, so SmartScreen may warn the first time.

## What it does

- A Windows service checks every hour. Between checks it only waits.
- When a tool changes, its running copy is restarted once someone is using that account, and not while one of its windows or menus is open.
- A tool you closed stays closed until the next sign-in. A tool whose start with Windows you turned off stays off. The exception is before the first sign-in after a tool was installed: until then, the updater puts a missing start entry back.
- Icons are placed once per account, in this order: Account Switcher, Power Profile Tray, Notification Pipe, Windows Messages Pipe, then OneDrive if it is showing. Changes you make by hand afterwards stay.

**Icon placement is not an official Windows feature.** Microsoft [leaves it to the user](https://learn.microsoft.com/windows/win32/shell/notification-area). The updater edits the values Explorer itself stores in `HKEY_CURRENT_USER\Control Panel\NotifyIconSettings`. A Windows update could change that, and then you would drag the icons yourself. A new order may appear only after the next sign-in.

## Security

- The service runs as SYSTEM, because it replaces files in Program Files, including one that Account Switcher runs as SYSTEM.
- It installs only what is listed in `release/manifest.txt`, which must be signed with the publisher's key. The public half is in `src/public_key.h`. Whoever holds the private key can install software on the PCs that use this updater, so it is not in this repository.
- Files are copied to a folder only administrators can write, checked there for size and SHA-256, and then moved into place. A failed move puts the old file back.
- Older releases are refused, even if signed.
- The list can't name new places to install to. A new tool needs a new version of the updater.
- People signed in at the PC can ask the service to check now or to add or remove one of the known tools, and nothing else.
- If there is a `release` folder next to the .exe you install from, it is used as a second source. It gets the same checks.

## Publish a release

```
python3 tools/publish.py KEY.pem path/to/PowerProfileTray.exe
```

This copies the .exe to `release/` and signs a new list. Raise the tool's version first. Commit and push; PCs pick it up within an hour. For the updater itself, build it and publish `dist/DevToolsUpdater.exe` the same way.

To add a tool, see the comment above `kTool` in `src/main.c`.

## Build

**Visual Studio:** install [Build Tools](https://visualstudio.microsoft.com/downloads/) with **Desktop development with C++**, open **x64 Native Tools Command Prompt for VS**, `cd` here, run `build.bat`. This way is untested.

**MinGW-w64 (Linux or WSL):** `sudo apt install gcc-mingw-w64-x86-64`, then `./build.sh`.

`tests/run.sh` runs a test build under Wine with a throwaway key and a local server. It covers installing, updating, refusing bad releases, choosing tools and icon placement values, but not how Windows itself behaves.

## License

[MIT](LICENSE)
