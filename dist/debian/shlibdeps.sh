#!/bin/sh
# dpkg-shlibdeps for our .debs, which are built on Ubuntu 24.04 but meant for
# Debian 13 and newer Ubuntus too. 24.04 renamed libraries for its 64-bit time_t
# transition (libqt6dbus6t64); on amd64 the others have the same library under
# the plain name, so accept either.
out=$(dpkg-shlibdeps "$@") || exit
printf '%s\n' "$out" |
    sed -E 's/(^|[ =])(lib[a-z0-9.+-]+)t64( \([^)]*\))?/\1\2t64\3 | \2\3/g'
