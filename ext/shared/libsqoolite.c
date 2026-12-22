/*
** 2026-12-22
**
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** This file is compiled to create libsqoolite.so. It is SQLite, plus:
**
**   preload.c:  Use the library in place of the SQLite built into Node.js
**   rows.c:     Pass many values at a time to and from a language runtime
*/
#ifndef _GNU_SOURCE
# define _GNU_SOURCE
#endif
#include "sqlite3.c"
#include "preload.c"
#include "rows.c"
