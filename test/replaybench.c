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
** Measure the throughput of concurrent writers. This program uses nothing
** that is specific to this version of SQLite, so that it may be linked
** against others for comparison.
**
**    replaybench DATABASE BEGIN NPROCESS THINK-USEC SECONDS STUCK ?WORKLOAD?
**
** Each of NPROCESS processes runs transactions, started by the SQL statement
** BEGIN, for the specified time. Each transaction reads, does THINK-USEC
** microseconds of other work, and then writes. WORKLOAD is one of:
**
**    own      Increment a row that belongs to the process (the default)
**    same     Increment a row that is the same for all
**    two      Move 1 from one to another of 1000 rows chosen at random
**    queue    Mark the oldest job as done, and add another
**
** If STUCK is non-zero, then one additional process opens a transaction,
** updates a row that nobody else uses, and then does nothing.
**
** The output is a single line of tab separated values: transactions
** committed per second, percentage that failed, and 50th percentile, 99th
** percentile and maximum time taken by a transaction in milliseconds.
** The effects of all transactions that succeed are checked to be present
** afterwards.
*/
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "sqlite3.h"

#define MXSAMPLE 200000

typedef struct Result Result;
struct Result {
  long nCommit;
  long nFail;
  int nSample;
  float aSample[MXSAMPLE];
};

static double now(void){
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec*1e3 + t.tv_nsec/1e6;
}

static int exec(sqlite3 *db, const char *zSql){
  return sqlite3_exec(db, zSql, 0, 0, 0);
}

static sqlite3 *openDb(const char *zDb){
  sqlite3 *db;
  if( sqlite3_open(zDb, &db) ) abort();
  sqlite3_busy_timeout(db, 5000);
  if( exec(db, "PRAGMA journal_mode=WAL") ) abort();
  if( exec(db, "PRAGMA synchronous=NORMAL") ) abort();
  return db;
}

static int step(sqlite3_stmt *p, sqlite3_int64 a, sqlite3_int64 b, int *pOut){
  int rc;
  if( sqlite3_bind_parameter_count(p)>0 ) sqlite3_bind_int64(p, 1, a);
  if( sqlite3_bind_parameter_count(p)>1 ) sqlite3_bind_int64(p, 2, b);
  while( (rc = sqlite3_step(p))==SQLITE_ROW ) *pOut = sqlite3_column_int(p, 0);
  return sqlite3_reset(p);
}

static void worker(
  const char *zDb,
  const char *zBegin,
  const char *zWork,
  int iWorker,
  int nThink,
  double tmEnd,
  Result *pRes
){
  static const char *azSql[] = {
    "SELECT n FROM t WHERE id=?",
    "UPDATE t SET n=? WHERE id=?",
    "SELECT id FROM job WHERE done=0 ORDER BY id LIMIT 1",
    "UPDATE job SET done=1 WHERE id=?",
    "INSERT INTO job(done) VALUES(0)"
  };
  sqlite3 *db = openDb(zDb);
  sqlite3_stmt *a[5];
  double tm = now();
  int bQueue = strcmp(zWork, "queue")==0;
  int bTwo = strcmp(zWork, "two")==0;
  int bSame = strcmp(zWork, "same")==0;
  int i;
  srand(iWorker+1);
  for(i=0; i<5; i++){
    if( sqlite3_prepare_v2(db, azSql[i], -1, &a[i], 0) ) abort();
  }
  while( tm<tmEnd ){
    int id = bSame ? 1 : iWorker*4+1;
    int id2 = 0;
    int n = 0;
    int n2 = 0;
    double tmNow;
    int rc = exec(db, zBegin);
    if( bTwo ){
      id = 1 + rand()%1000;
      id2 = 1 + (id + rand()%999)%1000;
    }
    if( rc==SQLITE_OK ) rc = step(a[bQueue ? 2 : 0], id, 0, &n);
    if( rc==SQLITE_OK && bTwo ) rc = step(a[0], id2, 0, &n2);
    if( rc==SQLITE_OK && nThink ) usleep(nThink);
    if( bQueue ){
      if( rc==SQLITE_OK ) rc = step(a[3], n, 0, 0);
      if( rc==SQLITE_OK ) rc = step(a[4], 0, 0, 0);
    }else{
      if( rc==SQLITE_OK ) rc = step(a[1], n+1, id, 0);
      if( rc==SQLITE_OK && bTwo ) rc = step(a[1], n2-1, id2, 0);
    }
    if( rc==SQLITE_OK ) rc = exec(db, "COMMIT");
    if( rc==SQLITE_OK ){
      pRes->nCommit++;
    }else{
      if( (rc&0xff)!=SQLITE_BUSY ){
        fprintf(stderr, "error: %s\n", sqlite3_errmsg(db));
        exit(1);
      }
      pRes->nFail++;
      if( !sqlite3_get_autocommit(db) ) exec(db, "ROLLBACK");
    }
    tmNow = now();
    if( pRes->nSample<MXSAMPLE ){
      pRes->aSample[pRes->nSample++] = (float)(tmNow - tm);
    }
    tm = tmNow;
  }
  for(i=0; i<5; i++) sqlite3_finalize(a[i]);
  sqlite3_close(db);
}

static int cmpFloat(const void *a, const void *b){
  float x = *(const float*)a;
  float y = *(const float*)b;
  return (x>y) - (x<y);
}

static long scalar(sqlite3 *db, const char *zSql){
  sqlite3_stmt *p;
  long iRet;
  if( sqlite3_prepare_v2(db, zSql, -1, &p, 0) ) abort();
  sqlite3_step(p);
  iRet = (long)sqlite3_column_int64(p, 0);
  sqlite3_finalize(p);
  return iRet;
}

int main(int argc, char **argv){
  static const char *azSuffix[] = { "", "-wal", "-shm", "-ids", "-ids-shm" };
  const char *zWork;
  sqlite3 *db;
  Result *aRes;
  float *aAll;
  double tmEnd;
  long nCommit = 0, nFail = 0, nAll = 0;
  int nProc, nThink, nSec, bStuck;
  int i;
  pid_t pidStuck = 0;

  if( argc!=7 && argc!=8 ){
    fprintf(stderr,
        "Usage: %s DATABASE BEGIN NPROCESS THINK-USEC SECONDS STUCK ?WORKLOAD?\n",
        argv[0]);
    return 2;
  }
  nProc = atoi(argv[3]);
  nThink = atoi(argv[4]);
  nSec = atoi(argv[5]);
  bStuck = atoi(argv[6]);
  zWork = argc==8 ? argv[7] : "own";
  if( nProc>240 ) nProc = 240;
  for(i=0; i<5; i++){
    char *z = sqlite3_mprintf("%s%s", argv[1], azSuffix[i]);
    unlink(z);
    sqlite3_free(z);
  }
  db = openDb(argv[1]);
  if( exec(db,
      "CREATE TABLE t(id INTEGER PRIMARY KEY, n INTEGER, pad);"
      "CREATE TABLE job(id INTEGER PRIMARY KEY, done);"
      "CREATE INDEX jobdone ON job(done, id);"
      "WITH s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<1000)"
      " INSERT INTO t SELECT i, 0, hex(zeroblob(100)) FROM s;"
      "INSERT INTO job(done) SELECT 0 FROM t LIMIT 200;")
  ){
    abort();
  }
  sqlite3_close(db);

  aRes = mmap(0, sizeof(Result)*nProc, PROT_READ|PROT_WRITE,
              MAP_SHARED|MAP_ANONYMOUS, -1, 0);
  if( bStuck && (pidStuck = fork())==0 ){
    db = openDb(argv[1]);
    exec(db, argv[2]);
    exec(db, "UPDATE t SET n=0 WHERE id=1000");
    while( 1 ) pause();
  }
  usleep(100000);
  tmEnd = now() + nSec*1e3;
  for(i=0; i<nProc; i++){
    if( fork()==0 ){
      worker(argv[1], argv[2], zWork, i, nThink, tmEnd, &aRes[i]);
      exit(0);
    }
  }
  for(i=0; i<nProc; i++) wait(0);
  if( bStuck ){
    kill(pidStuck, SIGKILL);
    wait(0);
  }

  aAll = malloc(sizeof(float)*MXSAMPLE*nProc);
  for(i=0; i<nProc; i++){
    nCommit += aRes[i].nCommit;
    nFail += aRes[i].nFail;
    memcpy(&aAll[nAll], aRes[i].aSample, sizeof(float)*aRes[i].nSample);
    nAll += aRes[i].nSample;
  }
  qsort(aAll, nAll, sizeof(float), cmpFloat);
  db = openDb(argv[1]);
  if( scalar(db, "SELECT count(*) FROM job WHERE done=1")
         !=(strcmp(zWork, "queue")==0 ? nCommit : 0)
   || (strcmp(zWork, "own")==0 || strcmp(zWork, "same")==0 ? nCommit : 0)
         !=scalar(db, "SELECT sum(n) FROM t")
  ){
    fprintf(stderr, "TRANSACTIONS WERE LOST\n");
    return 1;
  }
  sqlite3_close(db);
  printf("%.0f\t%.2f\t%.2f\t%.2f\t%.0f\n", (double)nCommit/nSec,
      100.0*nFail/(nFail+nCommit),
      aAll[nAll/2], aAll[(long)(nAll*0.99)], aAll[nAll-1]);
  return 0;
}
