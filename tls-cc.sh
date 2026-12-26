#!/bin/sh
# Append OpenSSL's compiler and linker flags to a native C compiler command.
set -eu
mode=$1
shift
rpath=0
case "$mode" in
    --compile) pkg_flags=--cflags ;;
    --link)
        pkg_flags='--cflags --libs'
        if [ "$(uname -s)" = Linux ]; then rpath=1; fi
        ;;
    *) exit 2 ;;
esac

prefix=
if ! flags=$("${PKG_CONFIG:-pkg-config}" $pkg_flags openssl 2>/dev/null); then
    if command -v brew >/dev/null 2>&1; then
        for formula in openssl@3 openssl; do
            candidate=$(brew --prefix "$formula" 2>/dev/null) || continue
            if [ -f "$candidate/include/openssl/ssl.h" ]; then prefix=$candidate; break; fi
        done
    fi
    if [ -z "$prefix" ]; then
        for candidate in /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3 /home/linuxbrew/.linuxbrew/opt/openssl@3; do
            if [ -f "$candidate/include/openssl/ssl.h" ]; then prefix=$candidate; break; fi
        done
    fi
    flags=
    if [ "$mode" = --link ]; then flags='-lssl -lcrypto'; fi
fi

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
if [ -n "$prefix" ]; then
    set -- "$@" "-I$prefix/include"
    if [ "$mode" = --link ]; then
        set -- "$@" "-L$prefix/lib"
        if [ "$rpath" = 1 ]; then set -- "$@" "-Wl,-rpath,$prefix/lib"; fi
    fi
fi
exec "$@" $flags
