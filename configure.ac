AC_PREREQ([2.69])
AC_INIT([nebu], [1.0], [https://github.com/haschka/nebu/issues],
        [nebu], [https://github.com/haschka/nebu])
AC_CONFIG_SRCDIR([nebu.c])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([1.13 foreign -Wall dist-xz no-dist-gzip])
AM_SILENT_RULES([yes])

AC_PROG_CC
PKG_PROG_PKG_CONFIG

AC_SEARCH_LIBS([floor], [m])
dnl pango >= 1.44 shapes all text with HarfBuzz and orders it with FriBidi,
dnl which is what makes Arabic and other right-to-left text render correctly.
PKG_CHECK_MODULES([DEPS], [x11 cairo cairo-xlib pangocairo >= 1.44])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
