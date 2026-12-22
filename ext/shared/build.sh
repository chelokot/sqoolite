#!/bin/sh
# Build the shared library from the amalgamation:
#
#   sh ext/shared/build.sh DIRECTORY OUTPUT [deno]
#
# DIRECTORY contains sqlite3.c, made after ./configure --enable-update-limit. By default the options are those that Bun and
# Node.js use for the SQLite that is part of them. With "deno" they are those of
# the library that @db/sqlite downloads, which among others enforces foreign keys.
set -e
if [ "$3" = deno ]; then
  options="-DSQLITE_DEFAULT_FOREIGN_KEYS=1 -DSQLITE_DEFAULT_CACHE_SIZE=-16000
    -DSQLITE_DQS=0 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_ENABLE_STAT4
    -DSQLITE_SOUNDEX"
else
  options="-DSQLITE_ENABLE_DBPAGE_VTAB -DSQLITE_ENABLE_DBSTAT_VTAB
    -DSQLITE_ENABLE_PERCENTILE -DSQLITE_ENABLE_RBU -DSQLITE_ENABLE_SESSION
    -DSQLITE_ENABLE_PREUPDATE_HOOK -DSQLITE_ENABLE_CARRAY
    -DSQLITE_ENABLE_UNLOCK_NOTIFY -DSQLITE_MAX_VARIABLE_NUMBER=250000"
fi
case "$(uname)" in
  Darwin) link="-dynamiclib -arch arm64 -arch x86_64" ;;
  *)      link="-shared -s -Wl,-Bsymbolic" ;;
esac
${CC:-cc} -O2 -fPIC $link -I"$1" $options \
  -DSQLITE_ENABLE_COLUMN_METADATA -DSQLITE_ENABLE_MATH_FUNCTIONS \
  -DSQLITE_ENABLE_UPDATE_DELETE_LIMIT \
  -DSQLITE_ENABLE_FTS3 -DSQLITE_ENABLE_FTS3_PARENTHESIS -DSQLITE_ENABLE_FTS4 \
  -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE -DSQLITE_ENABLE_GEOPOLY \
  "$(dirname "$0")/libsqoolite.c" -o "$2" -lm -ldl -lpthread
