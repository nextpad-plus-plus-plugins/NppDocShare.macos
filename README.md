# NppDocShare for Nextpad++ (macOS)

Real-time collaborative editing of one document between two machines over a
plain TCP connection. macOS port of
[NppDocShare / NppNetNote](https://github.com/chcg/NppDocShare) 0.2 by Harry
(GPL-2.0-or-later, pinned `0fcbe05`) — the same plugin the Windows Plugins
Admin ships as **NppNetNote**.

One side opens the panel and clicks **Serve**; the other enters the address
and clicks **Connect** and receives the served document as a new tab. From
then on every keystroke on either side streams to the other and is merged by
the upstream DocView engine (concurrent inserts resolved by a precedence
token, overlapping deletes combined). Your own unconfirmed edits are
highlighted blue, the peer's edits green. A small chat sits in the panel.

The wire format is byte-identical with the Windows NppNetNote 0.2 binary, so
a Mac and a Windows machine can share a document with each other.

## Panel (Plugins > NppDocShare > Peer2Peer Document Sharing)

Address + port (remembered across sessions), Connect / Serve / Disconnect, a
status line, the shared document's name, chat, and the peer's address. On
Nextpad++ 1.1.5 and later, incoming edits apply immediately even while the
shared document's tab is in the background. On older hosts they are parked
and the panel shows how many are waiting; they apply the moment the tab
becomes active again (local edits can only happen in the active tab there,
so ordering is safe — see below).

## Security — read this

The protocol is **plaintext TCP with no authentication or encryption**:
anyone who can reach the port receives the whole document and can inject
edits and chat. Use it only on a trusted LAN, a VPN (Tailscale and the like),
or an SSH tunnel. Serving may also trigger the macOS local-network/firewall
permission prompt.

Other honest limitations, inherited from upstream 0.2: exactly two
participants; the merge engine handles everyday concurrent typing (the port
adds a 1300-check convergence suite over it) but is not an OT/CRDT — after a
wild simultaneous-editing session, use the connection's MD5 sync check if in
doubt; the client's copy is a new unsaved document (saving it saves a local
copy).

## Layout

- `src/DocView.*` — the upstream merge engine, verbatim.
- `src/MD5.*` — upstream (RSA reference MD5); one fix: `UINT4` is a true
  32-bit type (`unsigned long` is 64-bit on macOS and silently produced
  wrong digests).
- `src/Packet.*` — the upstream wire protocol. `char16_t` replaces `wchar_t`
  in the file-name/chat fields (Windows wchar_t is 2 bytes on the wire;
  macOS wchar_t is 4), static_asserts pin every wire struct size, and the
  upstream `reference()` refcount typo (decrement instead of increment) is
  fixed.
- `src/Socket.*`, `src/ServerSocket.*` — BSD-socket rewrites of the WinSock
  classes; the upstream timeout threads (which closed the socket to abort a
  blocking connect/accept) became non-blocking connect / poll loops watching
  an abort flag. Also fixes the upstream partial-send bug (`nrleft -= offset`).
- `src/PacketQueue.*` — std::thread/mutex/condition_variable rewrite of the
  Win32 queue; PostMessage notifications became callbacks.
- `src/NppDocShare.mm` — the macOS platform layer (AppKit docking panel,
  SCN_MODIFIED capture, remote-edit application, connection lifecycle).
- `tools/nds_peer.cpp` — a headless protocol peer (server or client) used
  for integration testing; also handy as a minimal reference implementation.
- `tests/` — port-written: DocView convergence scenarios incl. seeded
  randomized concurrent-editing rounds, and wire-format goldens +
  socketpair roundtrips.

The toolbar button uses the SF Symbol
`person.2.arrow.trianglehead.counterclockwise`, cropped to the glyph's true
bounding box and pre-rendered to PNGs by `tools/make_toolbar_icons.mm` (the
PNGs are committed, so the plugin itself still runs on macOS 11 regardless
of which SF Symbols version the dev machine has).

## Differences from the Windows build

- No hidden Scintilla (this host has no NPPM_CREATESCINTILLAHANDLE). On
  Nextpad++ 1.1.5+ the plugin addresses the share buffer directly by its
  BufferID (probed at runtime): remote edits apply wherever the tab sits and
  local edits — including host-made ones like Replace in Files — are
  recognised by the notification's source buffer id. On older hosts plugins
  address only the current editor: local edits are taken from the
  host-forwarded SCN_MODIFIED of the active tab; remote edits apply
  immediately while the shared tab is frontmost and are otherwise parked and
  drained on tab activation. Echo suppression is a re-entrancy guard rather
  than zeroing the Scintilla event mask, so the host (dirty flag, document
  map, other plugins) sees remote edits normally — the Windows build hid
  them, which is why it needed NPPM_MAKECURRENTBUFFERDIRTY.
- On Nextpad++ 1.1.5+ the client tab takes the served document's name
  (NPPM_SETUNTITLEDNAME) and the peer's encoding/EOL are applied to the
  buffer; on older hosts the tab keeps its "new N" title and the real name
  is shown in the panel instead. Language type is applied on every host.
- Indicators are allocated via NPPM_ALLOCATEINDICATOR (never fixed numbers)
  and styled per editor view.
- The last address/port are remembered in `NppDocShare.ini` (port addition;
  the Windows build's settings functions are empty stubs).
- The debug controls of the Windows dialog (Stop/Resume/Step/MD5 — hidden
  there too) are not in the panel; the MD5 sync check still answers requests
  from the peer.

## Build and test

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
ctest --test-dir build               # DocView convergence + wire-format suites
./build/nds_peer serve 20081 doc.txt # headless protocol peer for live testing
./build/nds_icons resources/icons    # regenerate the toolbar PNGs (committed)
cmake --install build                # ~/Library/Application Support/Nextpad++/plugins/NppDocShare
```

## Licence

GPL-2.0-or-later (see LICENSE), © 2008 Harry <harrybharry@users.sourceforge.net>;
macOS port © 2026. `doc/` keeps the upstream readme and protocol overview.
