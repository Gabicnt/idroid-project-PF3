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
// There is no 'IDSM': the kernel has no such packet, and its TCP reader
// closes the connection on any magic it does not know — so a client must
// never send one. The shared-memory path below is a second, separate
// client of the same server: the TCP link keeps sending its frames while
// the memfd path is up, and the app reads and drops them (the socket stays
// open: input still goes over it, and power still comes through it). When
// the memfd path tears, the app stops dropping them and the TCP tiles carry
// the picture again — the same pixels, from the same picture, so no tile is
// lost; the next (re)connect starts with a full frame, which repairs any
// torn tile.
//
// # The shared-memory link (PanelShm) — tiles with no copy
//
// The server listens on a UNIX socket at <home>/.ikernel-shm/panel.sock
// (ikernel runs with --root <home>/root and no --scratch, so the shm
// directory is <root>/../.ikernel-shm; if --scratch is ever passed, the
// socket moves with it). The socket is display-only: input still goes over
// the TCP link, and the power message ('IDPW', same 16-byte shape as on
// TCP) is sent here too.
//   On connect the server sends a hello and the memfd, in one sendmsg:
//     u32 'IDPH', u32 tile size (128), u32 slot bytes, u32 memfd bytes,
//     plus the memfd fd attached with SCM_RIGHTS.
//   The memfd holds two slots of slot bytes each (16 MiB per slot, 32 MiB
//   total): slot 0 at offset 0, slot 1 at offset slot bytes. Each slot
//   starts with a u64 generation, then the frame's pixels at offset 8.
//   The client maps the whole memfd read-only and never writes it.
//   Per frame the server writes the changed tiles (or the whole frame) into
//   slot sequence % 2, bumps that slot's generation, then sends a
//   notification:
//     u32 'IDFM', u32 width, u32 height, u32 sequence, u64 generation,
//     u32 ntiles (28 bytes), then per tile: u32 x, u32 y, u32 w, u32 h,
//     u32 offset (20 bytes; offset of the tile's RGBA pixels inside the
//     slot, counting the 8-byte generation header).
//   Sequence is per client, 0, 1, 2, ... — one per frame actually sent to
//   that client, NOT the global change counter: a change with no pixel delta
//   sends no frame, so the change counter can jump by two between two frames
//   sent and would put them in the same slot. Keyed on frames sent,
//   consecutive frames always alternate slots.
//   ntiles 0 means the whole frame is in the slot at offset 8
//   (w * h * 4 bytes).
//   The client reads the tiles from the slot and checks the slot's
//   generation against the notification's, before and after the copy: a
//   mismatch means the server lapped it (it was more than two frames
//   behind), and it must resync. To resync the client sends u32 'IDFR' in
//   a 20-byte packet (the server's reader takes 20-byte packets, the same
//   shape as the TCP link's input); the server answers with a whole frame
//   in the memfd (ntiles 0) and re-seeds its tile hashes.
//   The client also sends 'IDNP' on this socket (20-byte packet, 1 where
//   the GPU's host shows the pictures) where the DisplayLink is loaded,
//   the same as on the TCP link.
//   A frame bigger than a slot (w * h * 4 > slot bytes - 8) is sent inline
//   as a plain 'IDFB' over this socket instead, header + pixels, like on
//   TCP.
//   A tile's pixels are the same RGBA bytes as over TCP, in the same tile
//   geometry (128x128 grid, clipped at the edges); the app applies them the
//   same way (PanelView.applyTiles). A whole frame from the memfd is one
//   tile (0, 0, width, height) with the frame's bytes.
