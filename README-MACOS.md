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

There are three things that don't work out of the box.

### 1. The FFmpeg decoder plugin is disabled

`decoder_plugins/ffmpeg/ffmpeg.c` was written against the FFmpeg 3.x API.
Homebrew ships FFmpeg 8.x, which has removed `avcodec_register_all`,
`av_register_all`, `av_lockmgr_register`, `AV_CODEC_CAP_TRUNCATED`, the
single-argument form of `avcodec_alloc_context3`, and more. Porting it is a
separate project, so `./configure` is invoked with `--without-ffmpeg`.

Available decoders without FFmpeg: **flac, vorbis (ogg), sndfile (wav/aiff/...),
speex**. This covers a lot of music but skips AAC/Opus/MP4/WMA. Add libmad for
mp3 if you need it (`brew install mad`, then drop `--without-mp3` and reconfigure).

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
