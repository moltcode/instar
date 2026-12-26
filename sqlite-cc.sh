#!/bin/sh
# Append SQLite's compiler and linker flags to a native C compiler command.
set -eu
mode=$1
shift
rpath=0
case "$mode" in
    --compile)
        flags=$("${PKG_CONFIG:-pkg-config}" --cflags sqlite3 2>/dev/null) || flags=
        ;;
    --link)
        flags=$("${PKG_CONFIG:-pkg-config}" --cflags --libs sqlite3 2>/dev/null) || flags=-lsqlite3
        if [ "$(uname -s)" = Linux ]; then rpath=1; fi
        ;;
    *) exit 2 ;;
esac

# pkg-config escapes spaces with backslashes. Split its flags without shell evaluation.
flags=$(printf '%s\n' "$flags" | awk -v rpath="$rpath" '
    function emit(flag) {
        if (flag == "") return
        print flag
        if (rpath && flag ~ /^-L./) print "-Wl,-rpath," substr(flag, 3)
    }
    {
        flag = ""
        for (i = 1; i <= length($0); i++) {
            ch = substr($0, i, 1)
            if (ch == "\\" && i < length($0)) {
                flag = flag substr($0, ++i, 1)
            } else if (ch ~ /[[:space:]]/) {
                emit(flag)
                flag = ""
            } else {
                flag = flag ch
            }
        }
        emit(flag)
    }
')
IFS='
'
set -f
exec "$@" $flags
