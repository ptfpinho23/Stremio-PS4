# Architecture

Stremio PS4 is a native C++17 app. A single codebase builds for:

- **PS4:** OpenOrbis homebrew, using Piglet (OpenGL ES 2.0) and the PS4's
  system libraries.
- **Desktop:** SDL2 and OpenGL ES 2, for development.

## Why native (and not an engine)

PS4 homebrew gets OpenGL ES 2.0 through Piglet, but it has no runtime shader
compiler. GLSL can't be compiled on the console, so engines such as Godot
can't run. The UI is drawn with three of the PS4's own precompiled
system-UI ("swordfish") shaders, which handle solid colours, textured images
and text masks. Video frames are converted from YUV to RGBA on the CPU with
SSE2, because there is no YUV shader.

## Layers

| Folder | PS4 | Desktop |
|---|---|---|
| `src/platform/` | `platform_ps4.cpp`: Piglet/EGL, DualShock 4, precompiled shaders, files, log | `platform_desktop.cpp`: SDL2 + GLES2 with GLSL copies of the shaders |
| `src/render/` | Renderer (rectangles, rounded shapes, images, fades, text) and FreeType glyph atlas | same |
| `src/core/` | JSON, Stremio models, the `Stremio` facade (session, QR sign-in, library, add-ons, Continue watching, notifications, catalogs, search, player progress rules), subtitle parsing and encoding conversion | same |
| `src/net/` | Async HTTP (`http_ps4.cpp`: libSceHttp), image cache, `ByteSource` (what the players read from) and the parallel range reader for HTTP video | `http_curl.cpp`: libcurl |
| `src/torrent/` | The torrent engine (below): BSD sockets with `SO_NBIO`, DNS through `sceNetResolver` | BSD sockets, `getaddrinfo` |
| `src/ui/` | Screens: sign-in, Home, Search, Library, Settings, details, player; theme tokens and shared components (docs/DESIGN.md) | same |
| `src/video/` | FFmpeg player (default) and AvPlayer hardware player | FFmpeg player |

The `Stremio` facade ports the parts of
[stremio-core](https://github.com/Stremio/stremio-core) the app needs:

- library items and Continue watching;
- notifications from `lastVideosIds` catalogues;
- the catalogue board, and search across add-on catalogues;
- meta and stream requests, and subtitles from add-ons;
- the player's progress rules: watched at 70%, credits at 90%, saving
  progress every 90 s.

## Video

- **`video_ffmpeg.cpp` (default):**
  - FFmpeg demuxes (MKV/MP4/TS) and decodes audio (AAC/AC3/E-AC3/DTS/
    TrueHD/Opus…) and, in software, video (H.264, HEVC including 10-bit,
    VP9, AV1) on 5 threads (6 above 1080p).
  - On PS4, H.264 and HEVC video can go to the console's decoder instead
    (`vdec2.cpp`, below): by default for video above 1080p, which software
    can't decode in real time; Settings → *Hardware decoding* makes it
    always or never (`hwdec=always|4k|off` in `player.cfg`). Anything the
    hardware refuses, or a failure while decoding, falls back to software
    from the current position.
  - When software decoding falls behind (decode time per packet above the
    packets' duration, measured over 1 s windows), the decoder is told to
    skip non-reference frames, and above 1080p then all B-frames; it steps
    back once there is headroom. Audio keeps flowing; fewer frames show.
  - Software-decoded frames are converted to RGBA on a thread of their own
    (two queued at most), so the decode thread only decodes: at 3840x1920
    10-bit on the PS4 that's 31 ms of decoding plus 9 ms of conversion per
    24 fps frame, which didn't fit on one thread.
  - Stats (`VideoPlayer::stats()`): pictures decoded and frames shown per
    second, decode time per packet, conversion time per frame, late frames,
    and for HTTP streams the download speed, the video's bitrate, the bytes
    buffered and the rebuffer count. The player shows them top-left (Square;
    `stats=on` in `player.cfg`) and logs them every 10 s.
  - The audio output queue is the master clock.
  - Embedded subtitles (text and PGS/DVD images) and audio-track switching.
  - It reads the stream through a `ByteSource`: `RangeReader` for HTTP
    (Range requests in 1 MB blocks over 4 parallel connections, up to 24 MB
    ahead, redirects resolved once) or `TorrentStream` for magnet links.
    A block is readable while it downloads, a seek into the middle of one
    downloads it from there, and the file's first block and last two stay
    in memory (the header and Matroska's cues are read again between
    seeks), so opening a stream costs kilobytes rather than several whole
    blocks. `range_connections=1..8` in `player.cfg` changes the number of
    connections.
  - **Buffering.** Playback starts, and restarts after a stall, from
    `BUFFERING`: the clock (audio output) stays stopped until the decoded
    queues are full and the source has 1.5-8 s of the stream downloaded
    ahead (more when the connection is slower than the video). A stall is
    the demuxer waiting on the source for 0.25 s with no pictures or no
    sound left. When the download speed is below the file's average
    bitrate, the "Buffering…" line and the stats overlay say so: no player
    change fixes that case (measured on a PS4 on Wi-Fi: ~1.5 MB/s against
    3-4.5 MB/s 2160p streams, which showed as 5-7 fps).
  - For Matroska and MP4 over the network, probing is limited to 2 MB
    (FFmpeg's default read 5 MB before the first frame).
- **`vdec2.cpp` (PS4):** `libSceVideodec2`, the PS4's H.264 / HEVC decoder
  for applications (a CPU + GPU-compute decoder: `libSceVdecSavc2` /
  `libSceVdecShevc` through `libSceGnmDriver`), fed the access units FFmpeg
  demuxes (converted to Annex B with FFmpeg's `*_mp4toannexb` filters).
  - The library is loaded by path and its functions resolved with
    `sceKernelDlsym`, so a missing library or function costs a log line.
    The struct layouts (`vdec2_api.h`) come from the shadPS4 emulator's
    reimplementation, checked by size and confirmed on FW 11.02 (PS4
    Slim). Every call is still treated as fallible.
  - Measured on that console: 3840x1920 HEVC 10-bit decodes at ~15 ms per
    access unit with pipeline depth 3 (22 ms at depth 1; a 15 Mbps 8-bit
    stream took 47 ms at depth 1), i.e. 2160p plays in real time with the
    CPU mostly idle. The decoder reads an access unit after the call
    returns when pipelined: the last DPB + depth + 2 packets are kept
    alive (freeing them at once crashed the console).
  - One compute queue per process (`sceVideodec2AllocateComputeQueue`,
    pipe/queue ids tried in turn), decoder memory and the frame buffers in
    direct memory (Onion for what the CPU reads, Garlic for the decoder's
    GPU memory).
  - Each `sceVideodec2Decode` call gets a free frame buffer; `isAccepted`
    means the decoder keeps it until it comes back in an output info. Output
    is NV12 (pitch and coded height in the output info; 16-bit words for
    10-bit video), converted and then the buffer is free again.
  - Timestamps: the packet's pts goes in with the access unit and comes back
    in the picture info (confirmed on FW 11.02); if it doesn't match a
    submitted pts, the earliest submitted one is used.
  - **Pictures come out in decoding order** (a P-frame before the B-frames
    that precede it on screen), so the player keeps the converted frames in
    a small sorted buffer and releases the earliest once `max_num_reorder`
    (from the SPS) later ones are behind it.
  - Frame buffers are handed out least recently used first, from a pool of
    pipeline depth + 2, so a buffer isn't given back to the decoder right
    after it came out of it (that pattern ended in `FATAL_STATE` on the
    console).
  - The pipeline depth (access units decoding at once) decides the speed:
    at depth 1 a 3840x1920 call blocked for 22-47 ms on the console, more
    with bitrate (the entropy stage runs on the CPU). Each step costs ~30 MB
    of cpu+gpu memory and one frame buffer, so the deepest that fits the
    free direct memory is used, starting at 3.
  - 10-bit output is 16-bit words with the sample in the **low** bits
    (confirmed on FW 11.02: the words peak below 1024), unlike P010; the
    converter's shift is set from the first picture.
  - Log lines start with `vdec2:` — the memory sizes, the create result, the
    first picture's layout and the picture-info check are what to read when
    it misbehaves. `player.cfg` knobs for trying things without a rebuild
    are listed at the top of `vdec2.cpp`.
- **`video_avplayer.cpp`:**
  - The PS4's AvPlayer, for MP4/H.264, with `sceAudioOut` for sound.
  - AvPlayer reads through its file-replacement callbacks, which are
    answered on an I/O thread from the same `ByteSource` as FFmpeg.
  - It can be selected in Settings.
- **`nv12.h`:** SSE2 YUV 4:2:0 → RGBA conversion for NV12, I420, 10-bit
  planar and 16-bit NV12 (P010) input. It takes about 4 ms per 1080p frame
  on a PS4. `convert_rows_half` halves the picture while converting
  (2160p → 1080p for the 1080p screen): each output pixel is the mean of a
  2×2 luma block with the one 4:2:0 chroma sample that covers exactly those
  pixels, so the chroma isn't resampled and a 2160p frame costs about as
  much as a 1080p one. Both players use it for frames wider than 2560
  pixels (the FFmpeg one) or 1920 (AvPlayer).
- **Colour:** BT.709 for HD, BT.601 for SD, limited or full range. BT.2020
  HDR video gets the BT.709 matrix and no tone mapping yet, so it looks
  flat; see docs/ROADMAP.md.

## Torrents

Add-ons return torrent streams as `infoHash` + `fileIdx` + `sources`.
`StreamItem::playable_url()` turns them into a magnet link (`so=` carries the
file index), and `ByteSource::create` opens it as a `TorrentStream`. The
engine (`src/torrent/torrent_stream.cpp`) is a download-only BitTorrent
client for one file:

- **Peers** from UDP/HTTP trackers (the link's plus six public ones), a
  `get_peers`-only DHT client marked read-only (BEP 43), and peer exchange.
  Up to 80 connection attempts run at once and 50 peers stay connected; a
  peer that doesn't complete the handshake in 3 s counts as failed. When
  every address has been tried and few peers are sending, trackers and the
  DHT are asked again sooner (45 s / 15 s instead of 120 s / 60 s), and
  addresses that failed are retried after 30 s instead of 180 s.
- **Metadata** (the file list) comes from peers (`ut_metadata`) and is
  checked against the info-hash. `open()` returns once it's in and the file
  is picked: `so`, else the largest video.
- **Pieces** are fetched from the read position onwards: about 90 s of video
  at the rate the player reads (40–112 MiB), plus the file's last 2 MiB
  early, where MP4 and MKV keep their index. Blocks for the two most urgent
  pieces are re-requested from a second peer after 2 s. Every piece is SHA-1
  checked.
- **Memory only:** verified pieces stay in a 160 MiB cache, the ones
  farthest from the read position dropped first. Nothing is written to the
  PS4's hard drive (16 KiB random writes run at 6 MB/s there).
- **Threads:** one `poll()` loop owns all sockets; tracker announces and DNS
  run on short-lived threads, and the player's I/O thread waits in `read()`.

`build/torrent_fetch MAGNET [MiB] [seek] [pace MB/s]` (desktop) reports time
to the file list, first byte, speed and seek delay.

## Network safety

Add-ons and image hosts are untrusted, so the HTTP layer limits what they can
do (`src/net/urls.h`, unit tested):

- **Redirects.** A redirect to another origin drops the `Authorization`,
  `Cookie` and `Proxy-Authorization` headers from an add-on's
  `proxyHeaders`, as browsers and curl do. Other headers, such as `Referer`,
  are kept, because CDNs need them. The range reader then requests the final
  URL directly with the reduced set.
- **Sizes.** Responses are capped at 32 MB, and images at 16 MB. Before
  decoding, images larger than 8192 pixels on a side or 4096 × 4096 pixels
  in total are refused.
- **Log.** URLs are logged as their origin and last path segment
  (`urls::for_log`). Debrid links and add-on URLs carry account keys in the
  path or query.
- **Desktop files.** The data folder is `0700` and its files `0600`, because
  it holds the Stremio session.

## PS4 pitfalls

- **No automatic library loading.** Every system library must be loaded
  explicitly, with `sceSysmoduleLoadModule(Internal)` or
  `sceKernelLoadStartModule` and the sandbox path
  (`/<sceKernelGetFsSandboxRandomWord()>/common/lib/...`). Calling an
  unloaded library crashes with `PRX_NOT_RESOLVED_FUNCTION`.
- **Load order matters.** `sceUserServiceInitialize` and `sceAudioOutInit`
  crash unless their modules were loaded first.
- **GnmDriver.**
  - AvPlayer's H.264 decoder (`libSceVdecSavc`) needs `libSceGnmDriver`.
  - Once that is loaded, the system won't suspend or close the app until
    `sceGnmSubmitDone` is called (crash code
    `CPU_FAULT_SUBMITDONE_TIMEOUT_IN_SUSPEND_ASYNC`).
  - Calling it every frame stalls the GPU, so the app only calls it while
    the system UI covers the app.
- **Direct memory budget: 768 MB.** That is all the physically contiguous,
  GPU-visible memory this homebrew gets (measured on FW 11.02; the app logs
  it at start). Piglet reserves its pools from it up front: the sample
  values (250 + 512 MB) leave none for the video decoders, so the app uses
  128 MB (system) + 192 MB (video; the image cache is capped at ~110 MB to
  fit), leaving ~440 MB. The PS4's HEVC decoder needs 300-500 MB of it for
  4K (10-bit roughly doubles the 8-bit figures), so its DPB is sized from
  the stream's SPS and its blocks are mapped from several physical pieces.
  `piglet_system_mb` / `piglet_video_mb` in `player.cfg` change the pools
  without a rebuild.
- **Tiny stacks in callbacks.** AvPlayer calls its callbacks on threads with
  tiny stacks: don't log or allocate there.
- **libSceVideodec2 has no usable header.** OpenOrbis declares its functions
  as `void f()`; `src/video/vdec2_api.h` carries the real signatures and
  struct layouts, resolved with `sceKernelDlsym` at run time. The decoder
  needs libSceGnmDriver loaded, like AvPlayer's.
- **libSceHttp stack size.** libSceHttp fails with
  `INSUFFICIENT_STACKSIZE` on small stacks. All HTTP runs on threads with
  1 MB stacks.
- **No vsync.** `eglSwapBuffers` blocks forever with vsync on, so the app
  caps itself at 60 fps.
- **Non-blocking sockets.** `fcntl(O_NONBLOCK)` silently does nothing,
  both the libc and the libkernel one. Only
  `setsockopt(SOL_SOCKET, 0x1200 /* SO_NBIO */)` works.
- **DNS.** `getaddrinfo` fails; `sceNetResolverStartNtoa` (with a pool from
  `sceNetPoolCreate`) works. A process can have at most 256 sockets.
- **Texture row width.** Uploading a 1436-pixel-wide video frame took
  ~50 ms per frame; padded to 1440 it takes 1.7 ms. The FFmpeg player pads
  frame rows to a multiple of 32 pixels and draws only the picture's columns
  (`Texture::shown_width`).
- **System dialogs and the enter button.** With `ATTRIBUTE` 0 in
  `param.sfo`, system dialogs (the keyboard Search opens, `libSceImeDialog`)
  take Circle as enter and Cross as cancel: pressing Cross on a key closed
  the keyboard. The package sets `ATTRIBUTE` 2 (Cross is enter). The app
  doesn't read the controller while the keyboard is open.
- **Translucent text.** The text shader ignores the alpha of the fill
  colour, so translucent text is pre-blended toward the backdrop.

## Debugging on the console

See [BUILDING.md](../BUILDING.md#debugging-on-the-console).
