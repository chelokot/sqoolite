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
** This program checks that transactions run with "PRAGMA replay=ON" are
** serializable. It is linked against SQLite and run as:
**
**    replaystress DATABASE NPROCESS NTRANSACTION SEED ?NKILL?
**
** NPROCESS processes each commit NTRANSACTION random transactions. The
** statements that make up a transaction, and the values that they write,
** depend on the results of the statements before them. If a COMMIT fails
** because of a conflict then the transaction is attempted again. If NKILL is
** specified then that many times a process is killed and another started in
** its place.
**
** Each transaction saves everything that it observed, along with the
** position at which it was committed, in the database. Afterwards, the
** transactions are run again one at a time in the order that they were
** committed, on a new database. This must produce the same observations and
** the same database content.
*/
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "sqlite3.h"

#define NACCOUNT 40

static const char zSchema[] =
  "CREATE TABLE acc(id INTEGER PRIMARY KEY, bal INTEGER, grp INTEGER);"
  "CREATE INDEX accgrp ON acc(grp, bal);"
  "CREATE TABLE ord(id INTEGER PRIMARY KEY AUTOINCREMENT, acc, amt);"
  "CREATE TABLE item(id INTEGER PRIMARY KEY, ord REFERENCES ord, txt);"
  "CREATE TABLE uniq(k INTEGER UNIQUE, v);"
  "CREATE TABLE seq(n);"
  "CREATE TABLE history(pos INTEGER PRIMARY KEY, seed, observed);"
  "INSERT INTO seq VALUES(0);"
  "WITH s(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM s WHERE i<39) "
  "  INSERT INTO acc SELECT i, 100, i%4 FROM s;";

typedef struct Txn Txn;
struct Txn {
  sqlite3 *db;
  uint64_t rng;             /* Random number generator state */
  int bVerify;              /* True for the serial run */
  sqlite3_int64 aId[8];     /* Order ids to use, for the serial run */
  int nId;                  /* Number of orders inserted */
  char zObs[4000];          /* Text of all observations */
  int nObs;                 /* Bytes used in zObs */
};

static void fatal(sqlite3 *db, const char *zMsg){
  fprintf(stderr, "FATAL: %s: %s\n", zMsg, db ? sqlite3_errmsg(db) : "");
  exit(1);
}

/* Return a random number between 0 and n-1 */
static int rnd(Txn *p, int n){
  p->rng ^= p->rng<<13;
  p->rng ^= p->rng>>7;
  p->rng ^= p->rng<<17;
  return (int)((p->rng>>16) % (uint64_t)n);
}

static void observe(Txn *p, const char *zFmt, ...){
  va_list ap;
  va_start(ap, zFmt);
  sqlite3_vsnprintf(sizeof(p->zObs)-p->nObs, &p->zObs[p->nObs], zFmt, ap);
  va_end(ap);
  p->nObs += (int)strlen(&p->zObs[p->nObs]);
}

/*
** Run a statement with up to three integer parameters. Observe all results,
** and return the first column of the final row.
*/
static sqlite3_int64 run(Txn *p, const char *zSql, int a, int b, int c){
  sqlite3_stmt *pStmt;
  sqlite3_int64 iRet = 0;
  int rc;
  int i;
  if( sqlite3_prepare_v2(p->db, zSql, -1, &pStmt, 0) ) fatal(p->db, zSql);
  for(i=1; i<=sqlite3_bind_parameter_count(pStmt); i++){
    sqlite3_bind_int(pStmt, i, i==1 ? a : i==2 ? b : c);
  }
  while( (rc = sqlite3_step(pStmt))==SQLITE_ROW ){
    for(i=0; i<sqlite3_column_count(pStmt); i++){
      observe(p, "%s,", (const char*)sqlite3_column_text(pStmt, i));
    }
    iRet = sqlite3_column_int64(pStmt, 0);
  }
  if( rc!=SQLITE_DONE ){
    if( (rc&0xff)!=SQLITE_CONSTRAINT ) fatal(p->db, zSql);
    observe(p, "!%d", sqlite3_extended_errcode(p->db));
  }else if( !sqlite3_stmt_readonly(pStmt) ){
    observe(p, "#%d", sqlite3_changes(p->db));
  }
  observe(p, ";");
  sqlite3_finalize(pStmt);
  return iRet;
}

/*
** Run the body of the transaction. Everything done here is determined by the
** seed and by the content of the database.
*/
static void body(Txn *p){
  int nOp = 1 + rnd(p, 5);
  while( nOp-- > 0 ){
    int a = rnd(p, NACCOUNT);
    int b = rnd(p, NACCOUNT);
    switch( rnd(p, 9) ){
      case 0: {
        /* Transfer half of the balance of one account to another */
        int bal = (int)run(p, "SELECT bal FROM acc WHERE id=?", a, 0, 0);
        run(p, "UPDATE acc SET bal=? WHERE id=?", bal - bal/2, a, 0);
        run(p, "UPDATE acc SET bal=bal+? WHERE id=?", bal/2, b, 0);
        break;
      }
      case 1:
        run(p, "UPDATE acc SET bal=bal+1 WHERE id=?", a, 0, 0);
        break;
      case 2: {
        /* An order and its items. The id of the order is observed. */
        sqlite3_int64 iOrd;
        if( p->nId>=8 ) break;
        if( p->bVerify ){
          char zSql[200];
          sqlite3_snprintf(sizeof(zSql), zSql,
              "INSERT INTO ord VALUES(%lld, ?, ?)", p->aId[p->nId]);
          run(p, zSql, a, b, 0);
        }else{
          run(p, "INSERT INTO ord(acc, amt) VALUES(?, ?)", a, b, 0);
        }
        iOrd = sqlite3_last_insert_rowid(p->db);
        observe(p, "id=%lld;", iOrd);
        p->aId[p->nId++] = iOrd;
        run(p, "INSERT INTO item(ord, txt) VALUES(?, ?), (?1, ?3)",
            (int)iOrd, a, b);
        break;
      }
      case 3:
        run(p, "SELECT id, bal FROM acc WHERE grp=? ORDER BY bal DESC, id "
               "LIMIT 2", a%4, 0, 0);
        break;
      case 4:
        /* Move an account to a different group, if it is rich enough */
        if( run(p, "SELECT bal FROM acc WHERE id=?", a, 0, 0)>100 ){
          run(p, "UPDATE acc SET grp=(grp+1)%4 WHERE id=?", a, 0, 0);
        }
        break;
      case 5:
        run(p, "INSERT INTO uniq VALUES(?, ?)", rnd(p, 200), a, 0);
        break;
      case 6:
        run(p, "DELETE FROM uniq WHERE k BETWEEN ? AND ?", a*5, a*5+3, 0);
        break;
      case 7: {
        /* A savepoint that is rolled back depending on what is read */
        run(p, "SAVEPOINT s", 0, 0, 0);
        run(p, "UPDATE acc SET bal=0 WHERE grp=?", a%4, 0, 0);
        if( run(p, "SELECT count(*) FROM uniq WHERE k<?", a, 0, 0)%8 ){
          run(p, "ROLLBACK TO s", 0, 0, 0);
        }
        run(p, "RELEASE s", 0, 0, 0);
        break;
      }
      case 8:
        run(p, "UPDATE acc SET bal=bal+10 WHERE id IN (?, ?) RETURNING bal",
            a, b, 0);
        break;
    }
  }
}

/* Statement used to save a transaction in the history table */
static sqlite3_stmt *pSave = 0;

/*
** Attempt a single transaction. Return true if it is committed.
*/
static int attempt(sqlite3 *db, sqlite3_int64 iSeed, int nUsleep){
  Txn t;
  int rc;
  memset(&t, 0, sizeof(t));
  t.db = db;
  t.rng = (uint64_t)iSeed * 0x9E3779B97F4A7C15ULL + 1;
  if( sqlite3_exec(db, "BEGIN", 0, 0, 0) ) fatal(db, "BEGIN");
  body(&t);
  if( nUsleep ) usleep(nUsleep);

  /* Save the position. The application does not observe this, so it does not
  ** cause conflicts by itself. */
  if( pSave==0 && sqlite3_prepare_v2(db,
        "INSERT INTO history VALUES((SELECT n FROM seq), ?, ?)", -1, &pSave, 0)
  ){
    fatal(db, "prepare");
  }
  if( sqlite3_exec(db, "UPDATE seq SET n=n+1", 0, 0, 0) ) fatal(db, "seq");
  sqlite3_bind_int64(pSave, 1, iSeed);
  sqlite3_bind_text(pSave, 2, t.zObs, -1, SQLITE_STATIC);
  sqlite3_step(pSave);
  if( sqlite3_reset(pSave) ) fatal(db, "history");

  rc = sqlite3_exec(db, "COMMIT", 0, 0, 0);
  if( rc==SQLITE_OK ) return 1;
  if( sqlite3_extended_errcode(db)!=SQLITE_BUSY_SNAPSHOT ) fatal(db, "COMMIT");
  if( sqlite3_exec(db, "ROLLBACK", 0, 0, 0) ) fatal(db, "ROLLBACK");
  return 0;
}

static void worker(const char *zDb, int iWorker, int nTxn, int iSeed){
  sqlite3 *db;
  int i;
  sqlite3_stmt *pStmt;
  if( sqlite3_open(zDb, &db) ) fatal(db, "open");
  sqlite3_exec(db, "PRAGMA replay=ON; PRAGMA busy_timeout=20000", 0, 0, 0);
  for(i=0; i<nTxn; i++){
    sqlite3_int64 s = (((sqlite3_int64)iSeed<<8) + iWorker)*1000000 + i;
    while( !attempt(db, s, (int)(s%3)*150) ){}
  }
  sqlite3_prepare_v2(db, "PRAGMA replay_stats", -1, &pStmt, 0);
  sqlite3_step(pStmt);
  printf("worker %2d: replayed=%d conflicts=%d\n", iWorker,
      sqlite3_column_int(pStmt, 0), sqlite3_column_int(pStmt, 2));
  sqlite3_finalize(pStmt);
  sqlite3_finalize(pSave);
  if( sqlite3_close(db) ) fatal(db, "close");
}

static char *content(sqlite3 *db){
  sqlite3_stmt *pStmt;
  char *zRet;
  if( sqlite3_prepare_v2(db,
      "SELECT (SELECT group_concat(id||':'||bal||':'||grp) FROM "
      "          (SELECT * FROM acc ORDER BY id)) || '|' || "
      "       (SELECT group_concat(id||':'||acc||':'||amt) FROM "
      "          (SELECT * FROM ord ORDER BY id)) || '|' || "
      "       (SELECT group_concat(ord||':'||txt) FROM "
      "          (SELECT * FROM item ORDER BY ord, txt)) || '|' || "
      "       (SELECT group_concat(k||':'||v) FROM "
      "          (SELECT * FROM uniq ORDER BY k))", -1, &pStmt, 0)
   || sqlite3_step(pStmt)!=SQLITE_ROW
  ){
    fatal(db, "content");
  }
  zRet = sqlite3_mprintf("%s", sqlite3_column_text(pStmt, 0));
  sqlite3_finalize(pStmt);
  return zRet;
}

/*
** Run all committed transactions again, one at a time, and check that the
** results are the same. The ids assigned to new orders are taken from the
** saved observations, as any unused id is acceptable. If nExpect is not
** negative then it is the number of transactions that must be present.
*/
static void verify(const char *zDb, int nExpect){
  sqlite3 *db;
  sqlite3 *dbSerial;
  sqlite3_stmt *pHist;
  sqlite3_stmt *pCheck;
  char *zGot;
  char *zWant;
  int nTxn = 0;

  if( sqlite3_open(zDb, &db) ) fatal(db, "open");
  if( sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &pCheck, 0)
   || sqlite3_step(pCheck)!=SQLITE_ROW
   || strcmp((const char*)sqlite3_column_text(pCheck, 0), "ok")
  ){
    fatal(db, "integrity_check");
  }
  sqlite3_finalize(pCheck);

  if( sqlite3_open(":memory:", &dbSerial)
   || sqlite3_exec(dbSerial, zSchema, 0, 0, 0)
  ){
    fatal(dbSerial, "schema");
  }
  if( sqlite3_prepare_v2(db,
        "SELECT pos, seed, observed FROM history ORDER BY pos", -1, &pHist, 0)
  ){
    fatal(db, "history");
  }
  while( sqlite3_step(pHist)==SQLITE_ROW ){
    const char *zObs = (const char*)sqlite3_column_text(pHist, 2);
    const char *z;
    Txn t;
    int n = 0;
    nTxn++;
    if( sqlite3_column_int(pHist, 0)!=nTxn ) fatal(0, "gap in history");
    memset(&t, 0, sizeof(t));
    t.db = dbSerial;
    t.bVerify = 1;
    t.rng = (uint64_t)sqlite3_column_int64(pHist, 1)*0x9E3779B97F4A7C15ULL + 1;
    for(z=strstr(zObs, "id="); z && n<8; z=strstr(z+1, "id=")){
      t.aId[n++] = strtoll(z+3, 0, 10);
    }
    sqlite3_exec(dbSerial, "BEGIN", 0, 0, 0);
    body(&t);
    sqlite3_exec(dbSerial, "COMMIT", 0, 0, 0);
    if( strcmp(t.zObs, zObs) ){
      fprintf(stderr, "NOT SERIALIZABLE at %d:\n  %s\n  %s\n",
          nTxn, zObs, t.zObs);
      exit(1);
    }
  }
  sqlite3_finalize(pHist);
  if( nExpect>=0 && nTxn!=nExpect ) fatal(0, "transactions are missing");

  zGot = content(db);
  zWant = content(dbSerial);
  if( strcmp(zGot, zWant) ){
    fprintf(stderr, "CONTENT DIFFERS:\n%s\n%s\n", zGot, zWant);
    exit(1);
  }
  printf("ok: %d transactions are serializable, %d bytes of content match\n",
      nTxn, (int)strlen(zGot));
  sqlite3_free(zGot);
  sqlite3_free(zWant);
  sqlite3_close(db);
  sqlite3_close(dbSerial);
}

int main(int argc, char **argv){
  sqlite3 *db;
  int nProc, nTxn, iSeed;
  int nKill = 0;
  pid_t aPid[100];
  int i;
  int bFail = 0;
  static const char *azSuffix[] = { "", "-wal", "-shm", "-ids", "-journal" };

  if( argc!=5 && argc!=6 ){
    fprintf(stderr, "Usage: %s DATABASE NPROCESS NTRANSACTION SEED ?NKILL?\n",
        argv[0]);
    return 2;
  }
  nProc = atoi(argv[2]);
  nTxn = atoi(argv[3]);
  iSeed = atoi(argv[4]);
  if( argc==6 ) nKill = atoi(argv[5]);
  if( nProc>100 ) nProc = 100;
  for(i=0; i<5; i++){
    char *z = sqlite3_mprintf("%s%s", argv[1], azSuffix[i]);
    unlink(z);
    sqlite3_free(z);
  }
  if( sqlite3_open(argv[1], &db)
   || sqlite3_exec(db, "PRAGMA journal_mode=wal", 0, 0, 0)
   || sqlite3_exec(db, zSchema, 0, 0, 0)
  ){
    fatal(db, "setup");
  }
  sqlite3_close(db);
  fflush(stdout);
  for(i=0; i<nProc; i++){
    if( (aPid[i] = fork())==0 ){
      worker(argv[1], i, nTxn, iSeed);
      exit(0);
    }
  }
  srand(iSeed);
  for(i=0; i<nKill; i++){
    int iKill = rand()%nProc;
    usleep(rand()%20000);
    kill(aPid[iKill], SIGKILL);
    waitpid(aPid[iKill], 0, 0);
    if( (aPid[iKill] = fork())==0 ){
      worker(argv[1], nProc+i, nTxn, iSeed);
      exit(0);
    }
  }
  for(i=0; i<nProc; i++){
    int status = 0;
    wait(&status);
    if( status ) bFail = 1;
  }
  if( bFail ) return 1;
  verify(argv[1], nKill ? -1 : nProc*nTxn);
  return 0;
}
