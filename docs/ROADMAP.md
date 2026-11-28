# Roadmap

Plans for Stremio PS4 after the first release, roughly in priority order.
Nothing here is promised.

## Release 1.0

- **Hardware check of the rename:** the app tile shows the new icon and name,
  and an existing session in `/data/stremio_tv/` moves to
  `/data/stremio_ps4/`, so users stay signed in after updating.
- **Tag v1.0.0.** CI builds the package and attaches it to the GitHub
  release.
- **Test builds from this repo:** `./build.sh ps4 --test N` with a separate
  title and content ID, so test packages install next to the release one. It
  replaces the older development copy that test builds still come from.

## Video

### Hardware decoding for everything

The PS4's H.264 / HEVC decoder (`src/video/vdec2.cpp`) is confirmed on a
PS4 Slim (FW 11.02) and is the default for video above 1080p. Next: make it
the default for all H.264 / HEVC video once 1080p content has had the same
amount of testing (Settings → Hardware decoding → "All H.264 / HEVC video"
turns it on today), and see whether the 2160p 10-bit case can get pipeline
depth 3 as well (it needs ~30 MB more direct memory than is left).

### HDR tone mapping

4K HDR (BT.2020 / PQ) is converted with the BT.709 matrix and no transfer
curve, so it looks flat and desaturated on the PS4's SDR output. The
converter needs a PQ → SDR curve (BT.2390-style knee) and the BT.2020 →
BT.709 matrix, cheap enough for the 2160p → 1080p path on a Jaguar core.

## Features

### Up next

When an episode ends, show a "Next episode in 10 s" card with Play and Cancel,
then start the next episode. `MetaItem::next_video` already finds it, and
the player already moves the library item to it after the credits. The new
parts are the card and finding the next episode's streams again, preferring
the same add-on and quality.

### Discover tab

Stremio's catalogue browser: pick a type, a catalogue and its filters (genre,
year, ...), then page through a poster grid. Home only shows the first items
of each catalogue, so most titles can only be reached by searching today.
`Catalog` already parses which extras a catalogue supports (`genre`, `skip`,
...); the genre options themselves still need parsing.

### Subtitle settings

Size, a timing offset for out-of-sync subtitles (± 0.25 s steps from the
player menu), and a background behind the text. These are remembered like
the subtitle language.

### Remove from Continue watching

Stremio's "dismiss" action for titles the user has stopped watching: reset
the item's progress and push it to the library, as stremio-core's
`RewindLibraryItem` does.

## Polish

### Image cache on disk

Keep downloaded artwork (shrunk, as already done for textures) in the data
folder, so Home and Library show posters instantly on launch instead of
downloading them every time.

### Details page extras

Rating, genres, runtime and cast, from fields add-ons already return in
their meta responses.

## Torrent engine

Torrents play through the built-in engine (docs/ARCHITECTURE.md#torrents).
What would make it reach more peers:

- **µTP (BEP 29):** many peers prefer it, and some routers only let it
  through. Today the engine speaks TCP only.
- **Protocol encryption (MSE/PE),** for peers and networks that require it.
- **IPv6** peers, trackers and DHT.
- **Remember good peers** per torrent for the next play, to start faster in
  small swarms.
