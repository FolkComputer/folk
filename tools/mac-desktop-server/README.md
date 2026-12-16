# mac-desktop-server

Runs on a Mac and serves its desktop and windows to Folk's
`builtin-programs/mac-desktop/` (the window picker / shlorp / window
sheets). See [docs/mac-desktop.md](../../docs/mac-desktop.md).

    ./run.sh            # compiles MacDesktopServer.swift, listens on :4274

Needs macOS 14+, Xcode or the Command Line Tools, and Screen Recording
permission for your terminal (macOS will ask the first time; restart
the server after granting it). Accessibility permission is optional
(for raising/resizing windows from Folk).

Environment: `MAC_DESKTOP_PORT` (default 4274), `MAC_DESKTOP_EXCLUDE`
(comma-separated apps to leave out of the stream; default `folk`).

`mock_server.py` is a stand-in with a fake desktop for testing without
a Mac (`pip install pillow`).
