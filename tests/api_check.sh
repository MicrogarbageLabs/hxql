#!/bin/sh
# api_check.sh - the public names, checked from outside (make check-api):
#  * the headers compile alone, in C99 and C++11, with every warning an error;
#  * tests/api.c pins exactly the functions, numbers and structs they have;
#  * a shared library exports exactly their functions;
#  * a C++ program links with the library and runs.
# Usage: api_check.sh CC CXX BUILD_DIR HXDS DOCS "SOURCES"
# Without a C++ compiler those parts are passed over, and it says so.
set -eu
CC=$1 CXX=$2 B=$3/api HXDS=$4 DOCS=$5 SOURCES=$6
mkdir -p "$B"
HEADERS="include/hxq_storage.h include/hxql.h"
D=
if [ "$DOCS" = 1 ]; then
    HEADERS="$HEADERS include/hxq_doc.h"
    D=-DHXQ_ENABLE_DOCS
fi
W="-Wall -Wextra -Wshadow -Wpedantic -Werror -fsyntax-only -Iinclude $D"
have_cxx=1
command -v "$CXX" > /dev/null 2>&1 || { have_cxx=0; echo "no C++ compiler ($CXX): C++ not checked"; }

for h in $HEADERS; do
    echo "#include \"${h#include/}\"" > "$B/alone.c"
    echo "typedef int not_empty;" >> "$B/alone.c"
    $CC -std=c99 $W "$B/alone.c"
    if [ $have_cxx = 1 ]; then
        cp "$B/alone.c" "$B/alone.cpp"
        $CXX -std=c++11 $W "$B/alone.cpp"
    fi
done

# the headers' functions; every one must have HXQ_API
sed -n 's/^HXQ_API [^(]*\(hxq_[a-z0-9_]*\)(.*/\1/p' $HEADERS | sort > "$B/declared"
if grep -nE '^[a-z][a-z0-9_ *]*hxq_[a-z0-9_]+\(' $HEADERS | grep -v typedef; then
    echo "declared without HXQ_API (above)"; exit 1
fi
same() { # what, expected, found
    if ! cmp -s "$2" "$3"; then
        echo "$1 (< the headers', > found):"; diff "$2" "$3" || true; exit 1
    fi
}
# tests/api.c's lists (with documents: all of it)
if [ "$DOCS" = 1 ]; then
    sed -n 's/^    P(\(hxq_[a-z0-9_]*\)),$/\1/p' tests/api.c | sort > "$B/pinned"
    same "functions in tests/api.c" "$B/declared" "$B/pinned"
    { sed -n 's/^#define \(HXQ_[A-Z_]*\) .*/\1/p' $HEADERS | grep -vE '^HXQ_(VERSION|API)'
      sed -n '/^typedef enum/,/^}/p' $HEADERS | sed 's,/\*.*,,' |
          grep -oE '\bHXQ_[A-Z_]+\b' ; } | sort -u > "$B/numbers"
    sed -n 's/^    V(\(HXQ_[A-Z_]*\), .*/\1/p' tests/api.c | sort > "$B/numbers_pinned"
    same "numbers in tests/api.c" "$B/numbers" "$B/numbers_pinned"
    sed -n '/^typedef struct [a-z_]*$/s/typedef struct //p' $HEADERS | sort > "$B/structs"
    sed -n 's/^    S(\(hxq_[a-z]*\), .*/\1/p' tests/api.c | sort > "$B/structs_pinned"
    same "structs in tests/api.c" "$B/structs" "$B/structs_pinned"
fi

# a shared library: what it exports
$CC -std=c99 -O1 -fPIC -fvisibility=hidden -DHXQ_BUILD $D -shared -Iinclude \
    -I"$HXDS/include" -I"$HXDS/src" $SOURCES -o "$B/libhxql.so"
nm -D --defined-only "$B/libhxql.so" | awk '{print $3}' | sort > "$B/exported"
same "the shared library's names" "$B/declared" "$B/exported"

if [ $have_cxx = 1 ]; then
    cat > "$B/prog.cpp" <<'EOF'
#include "hxql.h"
#ifdef HXQ_ENABLE_DOCS
#include "hxq_doc.h"
#endif
#include <cstring>
int main()
{
    hxq_options o;
    hxq_db *db = nullptr;
    char got[8];
    uint32_t n = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (hxq_version() != HXQ_VERSION || hxq_open(nullptr, &o, &db) != HXQ_OK ||
        hxq_put(db, "k", 1, "value", 5) != HXQ_OK ||
        hxq_get(db, "k", 1, got, sizeof got, &n) != HXQ_OK || n != 5 || std::memcmp(got, "value", 5))
        return 1;
#ifdef HXQ_ENABLE_DOCS
    hxq_docs *d = nullptr;
    if (hxq_docs_open(db, &d) != HXQ_OK || hxq_coll_create(d, "c") != HXQ_OK ||
        hxq_docs_close(d) != HXQ_OK)
        return 2;
#endif
    return hxq_close(db) == HXQ_OK ? 0 : 3;
}
EOF
    $CXX -std=c++11 -Wall -Wextra -Wpedantic -Werror $D -Iinclude "$B/prog.cpp" -L"$B" -lhxql \
        -Wl,-rpath,"$PWD/$B" -o "$B/prog"
    "$B/prog"
fi
echo "api: $(wc -l < "$B/declared") functions, as declared, pinned and exported"
