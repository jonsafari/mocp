# Building and Running MOC on macOS

MOC is Linux-first, but it builds and runs on macOS with a few caveats. This
note records what was needed on macOS 26 / Apple Silicon (Homebrew at
`/opt/homebrew`); the same recipe should work on Intel Macs after substituting
`/usr/local` everywhere.

## TL;DR

```bash
./build-macos.sh         # installs deps, configures, builds
make install             # installs to $HOME/.local by default
~/.local/bin/mocp        # launches the ncurses UI
```

To hear sound, you also need a JACK daemon (see "Running with audio" below).

## What's different from Linux

There are three things that don't work out of the box upstream — all patched
in this branch.

### 1. The FFmpeg decoder plugin was broken against FFmpeg 5+

`decoder_plugins/ffmpeg/ffmpeg.c` was written against the FFmpeg 3.x API. The
2.6-alpha3 source already carried partial fixes (for the `codecpar` /
`avcodec_send_packet` migrations), but several pieces still didn't compile
against FFmpeg 8.x:

- `<libavformat/avformat.h>` no longer transitively defines
  `LIBAVCODEC_VERSION_INT` or `AVCodecContext`, so every version-gated `#if`
  in the file silently evaluated as "ancient libav" and pulled in code that
  uses removed APIs.
- `av_get_channel_layout_nb_channels()` / `AVCodecContext.channels` /
  `channel_layout` / `request_channel_layout` were removed in FFmpeg 7;
  replaced by the `AVChannelLayout` struct introduced in 5.1.
- `AV_CODEC_CAP_TRUNCATED` / `AV_CODEC_FLAG_TRUNCATED` were removed in 5.0
  (truncated mode is gone).
- `AVStream.cur_dts` became private in 5.x.
- `avcodec_find_decoder` / `av_probe_input_format` / `av_guess_format`
  return `const` in 5.x.

This branch contains the port — all of the above are fixed with version
guards on `LIBAVCODEC_VERSION_INT`, so the file still builds against
FFmpeg 4.x as well. The full codec set (mp3, aac, opus, wma, ape, ...) is
available out of the box.

### 2. The AX_PTHREAD configure probe needs a warning relaxed

The macro's internal test program writes `static void routine(void *a) { a = 0; }`,
which clang flags as `-Wunused-but-set-parameter`. Combined with the `-Werror`
the probe uses, every variant of `-pthread` is reported as not working and
configure aborts with "I don't know how to compile pthreads code". The build
script exports `CFLAGS=-Wno-error=unused-but-set-parameter` to skip past it.

### 3. Berkeley DB 18 changed a callback signature

`db_msg_cb`'s prototype is now `(const DB_ENV *, const char *prefix, const char *msg)`
instead of `(const DB_ENV *, const char *msg)`. `tags_cache.c` carries a small
`#if DB_VERSION_MAJOR >= 18` patch so it builds against both old and new BDB.

## Running with audio

The only audio backend that builds on macOS is **JACK** (ALSA/OSS are
Linux-only, SNDIO is OpenBSD-only). JACK can route its output to CoreAudio.

```bash
# 1. Start a JACK server bridged to CoreAudio. -P = playback only,
#    which avoids the macOS microphone-permission prompt JACK triggers
#    when it tries to open the default device in duplex mode.
/opt/homebrew/opt/jack/bin/jackd -X coremidi -d coreaudio -P &

# 2. Point MOC at JACK.
mkdir -p ~/.moc
cat > ~/.moc/config <<'EOF'
SoundDriver = JACK
JackStartServer = no
JackClientName = "moc"
JackOutLeft = "system:playback_1"
JackOutRight = "system:playback_2"
EOF
chmod 600 ~/.moc/config

# 3. Play something.
~/.local/bin/mocp ~/Music              # interactive TUI
~/.local/bin/mocp --playit song.flac   # headless play
```

The MOC server is started automatically on first command; stop it with
`mocp --exit`. Stop the JACK daemon with `kill %1` (or whatever job/pid it
has).
