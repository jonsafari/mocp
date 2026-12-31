dnl ffmpeg

AC_ARG_WITH(ffmpeg, AS_HELP_STRING([--without-ffmpeg],
                                   [Compile without ffmpeg]))

if test "x$with_ffmpeg" != "xno"
then
	dnl These are the library versions released with FFmpeg 5.1.
	PKG_CHECK_MODULES(ffmpeg,
		[libavutil >= 57.28.100 libavcodec >= 59.37.100 libavformat >= 59.27.100],
		[ffmpeg_CPPFLAGS=`$PKG_CONFIG --cflags-only-I libavutil libavcodec libavformat`
		 AC_SUBST(ffmpeg_CPPFLAGS)
		 AC_SUBST(ffmpeg_CFLAGS)
		 AC_SUBST(ffmpeg_LIBS)
		 want_ffmpeg="yes"
		 DECODER_PLUGINS="$DECODER_PLUGINS ffmpeg"],
		[if $PKG_CONFIG --exists libavutil libavcodec libavformat
		 then
			AC_MSG_ERROR([You need FFmpeg of at least release 5.1 (or use --without-ffmpeg).])
		 fi])
fi

AM_CONDITIONAL([BUILD_ffmpeg], [test "$want_ffmpeg"])
AC_CONFIG_FILES([decoder_plugins/ffmpeg/Makefile])
