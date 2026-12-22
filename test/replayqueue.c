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
** This program checks that transactions run with "PRAGMA replay=ON" wait for
** each other if, and only if, they would otherwise conflict. It is linked
** against SQLite and run as:
**
**    replayqueue DATABASE
*/
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "sqlite3.h"

#define NPROC 8
#define NTXN  30
#define USWORK 3000               /* Time spent by the application, in us */

static const char *zDb;
static int nFail = 0;

static void check(int bOk, const char *zWhat, double r){
  printf("%-6s %s (%g)\n", bOk ? "ok" : "FAILED", zWhat, r);
  fflush(stdout);
  if( !bOk ) nFail++;
}

static double now(void){
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec*1e-9;
}

static sqlite3 *openDb(int msBusy){
  sqlite3 *db;
  if( sqlite3_open(zDb, &db) ){
    fprintf(stderr, "open: %s\n", sqlite3_errmsg(db));
    exit(1);
  }
  sqlite3_exec(db, "PRAGMA replay=ON; PRAGMA synchronous=OFF", 0, 0, 0);
  sqlite3_busy_timeout(db, msBusy);
  return db;
}

/* Run SQL with a single integer parameter. Return the error code. */
static int run(sqlite3 *db, const char *zSql, int iArg, int *piOut){
  sqlite3_stmt *pStmt = 0;
  int rc = sqlite3_prepare_v2(db, zSql, -1, &pStmt, 0);
  if( rc ) return rc;
  if( sqlite3_bind_parameter_count(pStmt) ) sqlite3_bind_int(pStmt, 1, iArg);
  while( sqlite3_step(pStmt)==SQLITE_ROW ){
    if( piOut ) *piOut = sqlite3_column_int(pStmt, 0);
  }
  return sqlite3_finalize(pStmt);
}

static int readRow(sqlite3 *db, int id, int *pn){
  int rc = run(db, "BEGIN", 0, 0);
  if( rc==SQLITE_OK ) rc = run(db, "SELECT n FROM t WHERE id=?", id, pn);
  return rc;
}
static int writeRow(sqlite3 *db, int id, int n){
  char zSql[100];
  int rc;
  sqlite3_snprintf(sizeof(zSql), zSql, "UPDATE t SET n=%d WHERE id=?", n);
  rc = run(db, zSql, id, 0);
  if( rc==SQLITE_OK ) rc = run(db, "COMMIT", 0, 0);
  if( rc ) run(db, "ROLLBACK", 0, 0);
  return rc;
}

/* Read row id, spend some time, and then increment it. */
static int increment(sqlite3 *db, int id){
  int n = 0;
  int rc = readRow(db, id, &n);
  usleep(USWORK);
  return rc ? rc : writeRow(db, id, n+1);
}

/* Take the first job that has not been started. */
static int takeJob(sqlite3 *db, int iUnused){
  int id = 0;
  int rc = run(db, "BEGIN", 0, 0);
  if( rc==SQLITE_OK ){
    rc = run(db, "SELECT id FROM job WHERE done=0 ORDER BY id LIMIT 1",0,&id);
  }
  usleep(USWORK);
  if( rc==SQLITE_OK ) rc = run(db, "UPDATE job SET done=1 WHERE id=?", id, 0);
  if( rc==SQLITE_OK ) rc = run(db, "INSERT INTO taken VALUES(?)", id, 0);
  if( rc==SQLITE_OK ) rc = run(db, "COMMIT", 0, 0);
  if( rc ) run(db, "ROLLBACK", 0, 0);
  return rc;
}

/*
** Run xTxn NTXN times in each of NPROC processes. The parameter is id, plus the
** number of the process if bOwn is true. Return the number of errors.
*/
static int parallel(int (*xTxn)(sqlite3*,int), int id, int bOwn){
  int nErr = 0;
  int i;
  fflush(stdout);
  for(i=0; i<NPROC; i++){
    if( fork()==0 ){
      sqlite3 *db = openDb(20000);
      int n = 0;
      int j;
      for(j=0; j<NTXN; j++) n += xTxn(db, id + (bOwn ? i : 0))!=SQLITE_OK;
      sqlite3_close(db);
      _exit(n);
    }
  }
  for(i=0; i<NPROC; i++){
    int status = 0;
    wait(&status);
    nErr += WIFEXITED(status) ? WEXITSTATUS(status) : 1000;
  }
  return nErr;
}

/*
** Start a process that reads row id in a transaction, and then does nothing.
*/
static pid_t startIdle(int id){
  int aPipe[2];
  char c = 0;
  pid_t pid;
  fflush(stdout);
  if( pipe(aPipe) ) exit(1);
  pid = fork();
  if( pid==0 ){
    int n;
    readRow(openDb(0), id, &n);
    c = (char)write(aPipe[1], "x", 1);
    while( 1 ) pause();
  }
  if( read(aPipe[0], &c, 1)!=1 ) exit(1);
  close(aPipe[0]);
  close(aPipe[1]);
  return pid;
}

int main(int argc, char **argv){
  sqlite3 *db;
  sqlite3 *db2;
  double t;
  pid_t pid;
  int n = 0;
  int n2 = 0;
  int nErr;
  int rc;

  if( argc!=2 ){
    fprintf(stderr, "Usage: %s DATABASE\n", argv[0]);
    return 2;
  }
  zDb = argv[1];
  db = openDb(0);
  rc = sqlite3_exec(db,
      "PRAGMA journal_mode=wal;"
      "DROP TABLE IF EXISTS t; DROP TABLE IF EXISTS job;"
      "DROP TABLE IF EXISTS taken;"
      "CREATE TABLE t(id INTEGER PRIMARY KEY, n);"
      "CREATE TABLE job(id INTEGER PRIMARY KEY, done);"
      "CREATE INDEX jobdone ON job(done, id);"
      "CREATE TABLE taken(id INTEGER PRIMARY KEY);"
      "WITH s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<1000)"
      "  INSERT INTO t SELECT i, 0 FROM s;"
      "INSERT INTO job SELECT id, 0 FROM t;", 0, 0, 0);
  if( rc ){
    fprintf(stderr, "setup: %s\n", sqlite3_errmsg(db));
    return 1;
  }
  sqlite3_close(db);

  /* Transactions that use the same row do not conflict */
  nErr = parallel(increment, 1, 0);
  check(nErr==0, "errors if all increment the same row", nErr);
  db = openDb(0);
  run(db, "SELECT n FROM t WHERE id=1", 0, &n);
  check(n==NPROC*NTXN-nErr, "increments", n);
  sqlite3_close(db);

  /* Nor do those that each take the first job from a queue */
  nErr = parallel(takeJob, 0, 0);
  check(nErr==0, "errors if all take jobs from a queue", nErr);
  db = openDb(0);
  run(db, "SELECT count(*) FROM taken", 0, &n);
  check(n==NPROC*NTXN-nErr, "jobs taken", n);
  sqlite3_close(db);

  /* Transactions that use different rows run in parallel */
  t = now();
  nErr = parallel(increment, 101, 1);
  t = now() - t;
  check(nErr==0, "errors if each uses its own row", nErr);
  check(t < 0.5*NPROC*NTXN*USWORK*1e-6, "seconds used", t);

  /* A process that is killed does not hold up others */
  db = openDb(10000);
  pid = startIdle(1);
  kill(pid, SIGKILL);
  waitpid(pid, 0, 0);
  t = now();
  rc = increment(db, 1);
  t = now() - t;
  check(rc==SQLITE_OK, "result code after the holder is killed", rc);
  check(t<2.0, "seconds used", t);
  sqlite3_close(db);

  /* One that is stuck does so for no longer than the busy timeout, and only
  ** those that use the same row */
  db = openDb(400);
  pid = startIdle(1);
  t = now();
  rc = increment(db, 2);
  t = now() - t;
  check(rc==SQLITE_OK, "result code for another row", rc);
  check(t<0.2, "seconds used", t);
  t = now();
  rc = increment(db, 1);
  t = now() - t;
  check(rc==SQLITE_OK, "result code if the holder is stuck", rc);
  check(t>0.35 && t<2.0, "seconds used", t);
  t = now();
  rc = increment(db, 1);
  t = now() - t;
  check(rc==SQLITE_OK && t<0.2, "seconds used the next time", t);
  kill(pid, SIGKILL);
  waitpid(pid, 0, 0);
  sqlite3_close(db);

  /* A thread that uses two connections never waits for itself. There may be
  ** a conflict, but it has no effect on transactions that do not. */
  db = openDb(5000);
  db2 = openDb(5000);
  t = now();
  for(nErr=0, n=0; n<100; n++){
    int a = 0;
    int b = 0;
    readRow(db, 5, &a);
    readRow(db2, 5, &b);
    if( writeRow(db2, 5, b+1)!=SQLITE_OK ) nErr += 1000;
    if( run(db2, "UPDATE t SET n=n+1 WHERE id=6", 0, 0) ) nErr += 1000;
    if( writeRow(db, 5, a+1)!=SQLITE_BUSY ) nErr += 1000;
    nErr += 1;
  }
  t = now() - t;
  check(nErr==100, "conflicts within a thread", nErr);
  check(t<2.0, "seconds used", t);
  sqlite3_close(db2);
  run(db, "SELECT n FROM t WHERE id=5", 0, &n);
  run(db, "SELECT n FROM t WHERE id=6", 0, &n2);
  check(n==100 && n2==100, "increments", n+n2);

  rc = sqlite3_exec(db, "PRAGMA integrity_check", 0, 0, 0);
  check(rc==SQLITE_OK, "integrity check", rc);
  sqlite3_close(db);
  printf("%d errors\n", nFail);
  return nFail>0;
}
