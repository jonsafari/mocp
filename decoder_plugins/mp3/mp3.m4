dnl libmad (mp3)

AC_ARG_WITH(mp3, AS_HELP_STRING([--without-mp3],
                                [Compile without mp3 support (libmad)]))

if test "x$with_mp3" != "xno"
then
	mad_OK="no"
	PKG_CHECK_MODULES(MAD, [mad], [mad_OK="yes"], [true])

	dnl The original libmad doesn't provide a pkg-config file.
	if test "x$mad_OK" = "xno"
	then
		AC_CHECK_LIB(mad, mad_stream_init,
			[AC_CHECK_HEADER([mad.h],
				[MAD_LIBS="-lmad"
				 mad_OK="yes"])])
	fi

	if test "x$mad_OK" = "xyes" -a "$HAVE_ID3TAG" = "yes"
	then
		want_mp3="yes"
		DECODER_PLUGINS="$DECODER_PLUGINS mp3"
	fi
fi

AM_CONDITIONAL([BUILD_mp3], [test "$want_mp3"])
AC_CONFIG_FILES([decoder_plugins/mp3/Makefile])
