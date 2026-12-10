// SPDX-License-Identifier: GPL-3.0-or-later

// The panel link's wire protocol, both transports (kernel/hostlink.h is the
// kernel's copy of the same words; this file is the app's, and the two must
// agree byte for byte). PanelView shows iOS VNC-style: it keeps the Bitmap
// between frames and only the tiles that changed are applied over it.
//
// # The TCP link (PanelLink, port 27042) — frames, tiles, power, input
//
// Server to client, 16-byte headers, little-endian:
//   a full frame: u32 'IDFB', u32 width, u32 height, u32 sequence, then
//     width * height * 4 bytes of RGBA (sent when the picture is not the one
//     sent last, and always when the size changes);
//   a tile update: u32 'IDFT', u32 width, u32 height, u32 sequence, then
//     u32 tile count, then per tile: u32 x, u32 y, u32 w, u32 h, then
//     w * h * 4 bytes of RGBA. Tiles are 128x128 pixels on a 128-pixel grid,
//     clipped at the frame's right and bottom edges (edge tiles are smaller).
//     x and y are pixel coordinates, origin top left. Only tiles whose
//     per-tile hash changed since the last sent frame are listed; a tile
//     update never carries the whole frame unless every tile changed.
//   the panel's power: u32 'IDPW', u32 on, u32 refresh rate, u32 0.
// Client to server, 20 bytes each (as before):
//   which pictures it takes: u32 'IDTL', u32 1, then zeros: tiles ('IDFT')
//     instead of full frames. Without it the server sends full frames, so
//     a client that never heard of tiles (tools/panel.py) keeps working.
//   which pictures it takes: u32 'IDNP', u32 1, then zeros: none that the
//     GPU's host shows itself (unchanged).
//   a touch change, a time, a button change: as before ('IDTC', 'IDTM',
//     'IDKY').
// The server resets its per-tile hashes when the frame size changes and
// sends a full 'IDFB' frame then, so a client that (re)connects or sees a
// resize always starts from a complete picture. A tile update for a size the
// client does not have yet is applied over a fresh (black) Bitmap of that
// size; the server's next full frame repairs any tile it did not send.
//
// # The shared-memory link (PanelShm) — tiles with no copy
//
// Once the app holds the memfd (below), the server stops sending frame bytes
// over TCP to that client and only rings the doorbell; the TCP link keeps
// carrying power, touches and keys. The client says so with u32 'IDSM',
// u32 1, then zeros (20 bytes, like 'IDTL'). If the shared-memory path
// fails, the client never sends 'IDSM' and TCP tiles keep flowing. The
// client re-sends 'IDTL' and, where the memfd is still mapped, 'IDSM' on
// every (re)connect, like 'IDNP'.
//   The memfd and its doorbell reach the app together, as SCM_RIGHTS on a
//   UNIX socket the server listens on at <home>/panel-shm.sock (the app's
//   files directory, where ikernel runs): first the memfd, then an eventfd.
//   The memfd, little-endian:
//     header, 64 bytes: u32 'IDFM', u32 generation, u32 width, u32 height,
//       u32 tile count, u32 tile directory offset (= 64), u32 pixels offset,
//       u32 reserved[9];
//     tile directory, tile count * 32 bytes: u32 x, u32 y, u32 w, u32 h,
//       u32 pixel offset (from the memfd's start), u32 pixel size (w*h*4),
//       u32 reserved[2];
//     pixel data, tiles packed in directory order.
//   The memfd is sized for a whole frame (width * height * 4 + 64 +
//   tile count * 32). If a generation does not fit the mapping the app has,
//   the reader treats it as a tear and falls back to TCP tiles; the frame size
//   does not change during a run in practice, so this is a safety net, not a
//   path the app re-enters.
//   Generation (the GPU submit ring's pattern, not a new one): 0 is empty.
//   The writer fills the tiles and the directory, issues a write barrier,
//   then bumps the generation by 2 (even: ready) and writes 1 (u64) to the
//   doorbell. An odd generation means "writing": the reader never reads
//   one. The reader waits on the doorbell, reads the generation, reads the
//   tiles, then reads the generation again; if it is not the same even
//   number, the read tore and is thrown away. Generations advance by exactly
//   2 per published frame: if the reader sees a jump (a generation it never
//   read), a generation was missed and some tiles may be lost, so it stops
//   reading the memfd and the TCP tiles take over; the next TCP connection
//   starts with a full frame, which repairs any torn tile.
//   A tile's pixels are the same RGBA bytes as over TCP, in the same tile
//   geometry (128x128 grid, clipped at the edges); the app applies them the
//   same way (PanelView.applyTiles).
