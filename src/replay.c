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
** This file implements transaction replay.
**
** When replay is enabled (PRAGMA replay=ON), an ordinary BEGIN opens a
** "BEGIN CONCURRENT" transaction. No lock is held while the application
** is working. In the meantime this module records each statement run by the
** transaction, along with a digest of everything the application was able to
** observe: result rows, error codes, change counts and the last insert rowid.
**
** If the COMMIT finds that another connection has modified a page that the
** transaction read, then instead of failing with SQLITE_BUSY_SNAPSHOT this
** module:
**
**   1) rolls the transaction back,
**   2) opens a "BEGIN IMMEDIATE" transaction,
**   3) runs the recorded statements again, and
**   4) commits, provided that the digest is unchanged.
**
** If the digest is unchanged then the application would have issued the very
** same statements had the transaction run at the point where it is now being
** committed, so the outcome is that of a serial execution. If the digest is
** different then there is a genuine conflict, and SQLITE_BUSY_SNAPSHOT is
** returned to the application.
**
** The same mechanism is used to upgrade a transaction part way through to
** one that holds the write lock ("escalation"). This is done before running
** statements that may not be part of a CONCURRENT transaction, such as those
** that modify the schema, and when the log grows too large.
**
** Conflicts are avoided where possible. Consider a transaction that reads a
** row, and then writes a new version of it that depends on the old. If two of
** these run at the same time then one must fail. So a statement that is known
** to be used in this way is not run until all other transactions that have run
** the same statement with the same parameters are finished ("queries that
** queue"). Those that use other parameters, and so most likely other rows, are
** not affected. Transactions that encounter a conflict regardless are run one
** at a time for a while.
**
** The final part of this file allocates rowids. Two concurrent transactions
** that insert into the same table would normally both be assigned the rowid
** following the largest one in their snapshot, and so the transaction that
** commits last would observe a different rowid when replayed. To avoid this
** connections coordinate using shared memory that belongs to a small file named
** "<database>-ids". Its content is purely advisory. If it is missing, stale or
** damaged then some extra conflicts or gaps in the sequence of rowids might
** result, but nothing else.
*/
#include "sqliteInt.h"
#include "vdbeInt.h"

#ifndef SQLITE_OMIT_CONCURRENT

/*
** Once the log and the uncommitted pages of a transaction exceed this many
** bytes, the transaction is escalated.
*/
#ifndef SQLITE_REPLAY_LIMIT
# define SQLITE_REPLAY_LIMIT (32*1024*1024)
#endif

typedef struct ReplayBlock ReplayBlock;
typedef struct ReplayRead ReplayRead;
typedef struct ReplayRowid ReplayRowid;
typedef struct ReplayRun ReplayRun;
typedef struct ReplaySpool ReplaySpool;
typedef struct ReplaySql ReplaySql;
typedef struct ReplayStep ReplayStep;
typedef struct ReplayVar ReplayVar;
typedef struct RowidRange RowidRange;
typedef struct RowidSlot RowidSlot;

/*
** Queries only queue if this is true.
*/
#if SQLITE_OS_UNIX && SQLITE_ATOMIC_INTRINSICS && __GCC_ATOMIC_LLONG_LOCK_FREE==2
# include <errno.h>
# include <pthread.h>
# include <signal.h>
# include <sys/stat.h>
# include <time.h>
# include <unistd.h>
# define REPLAY_QUEUE 1
#else
# define REPLAY_QUEUE 0
#endif

/* If QUEUE_NSHORT successive transactions of a connection each took less than
** QUEUE_USSHORT microseconds before COMMIT, and one of the last QUEUE_NCONTEND
** encountered contention, then the next waits for its turn. It costs less than
** working at the same time as others only to have to wait for the write lock.
** But only so long as the others make progress. The turn of one that takes more
** than QUEUE_MXTURN ms is over, as it is not so short after all. */
#define QUEUE_USSHORT  200
#define QUEUE_NSHORT     4
#define QUEUE_NCONTEND  64
#define QUEUE_MXTURN     2

/* Never hold the write lock while the application is working if one of the
** recent transactions took longer than this many microseconds. */
#define QUEUE_USLOCK 50000

/*
** The next rowid to use for table iRoot. See "Rowid allocation" below.
*/
struct RowidSlot {
  u32 iRoot;                      /* Root page of table */
  u32 nOpen;                      /* Open CONCURRENT transactions using slot */
  u32 iChange;                    /* Slot may be ignored from this commit on */
  u32 bLock;                      /* True while the slot is being updated */
  i64 iNext;                      /* Next unassigned rowid */
};
#define ROWID_NSLOT 512

/*
** Memory shared by all users of a database file. All of it is advisory.
*/
typedef struct RowidShm RowidShm;
struct RowidShm {
  RowidSlot aSlot[ROWID_NSLOT];   /* Rowid allocation */
  u32 aClass[1024];               /* What is known about SQL statements */
  u64 aQueue[2048];               /* Statements that may be run by one only */
};
#define ROWID_SHMSIZE 32768       /* Size of the shared memory region */

/*
** A range of rowids reserved by the current transaction.
*/
struct RowidRange {
  Pgno iRoot;                     /* Root page of table */
  u8 bOpen;                       /* True if included in RowidSlot.nOpen */
  int nBatch;                     /* Rowids obtained by last request */
  i64 iBase;                      /* Next rowid according to initial snapshot */
  i64 iFirst;                     /* First reserved rowid */
  i64 iEnd;                       /* One more than the last reserved rowid */
  i64 iUnused;                    /* One more than the largest rowid used */
};

/*
** State belonging to the "-ids" file of a single database.
*/
struct RowidSeq {
  sqlite3_file *fd;               /* The "-ids" file. NULL if unavailable */
  u32 iProcess;                   /* Identifies this process in aQueue[] */
  RowidShm *pShm;                 /* Shared memory belonging to fd */
  const char *zFile;              /* Name of file */
  int nRange, nRangeAlloc;        /* Used and allocated size of aRange[] */
  RowidRange *aRange;             /* One entry for each table */
};

/*
** Everything in the log other than the two arrays is allocated from a list of
** blocks, each twice the size of the last. The largest is kept for use by the
** next transaction.
*/
struct ReplayBlock {
  ReplayBlock *pNext;             /* Next block, which is half the size */
  i64 nByte;                      /* Bytes of space following this object */
};
#define REPLAY_BLOCKSIZE 2000     /* Size of first block */
#define REPLAY_KEEP      65536    /* Largest object to keep when idle */

/*
** A copy of the value of a bound parameter.
*/
struct ReplayVar {
  u16 flags;                      /* MEM_* flags */
  u8 enc;                         /* Encoding of string */
  int n;                          /* Bytes at u.z, or zeroes if MEM_Zero */
  union {
    double r;
    i64 i;
    const char *z;
  } u;
};

/*
** The text of an SQL statement. Successive runs of the same prepared
** statement share a single object.
*/
struct ReplaySql {
  ReplaySql *pNext;               /* Next in ReplayLog.pSql list */
  sqlite3_stmt *pStmt;            /* Idle statement for use by a replay */
  u8 prepFlags;                   /* Flags for sqlite3_prepare_v3() */
  char zSql[FLEXARRAY];           /* SQL text */
};

/* The size (in bytes) of a ReplaySql object with N bytes of SQL text */
#define SZ_REPLAYSQL(N) (offsetof(ReplaySql,zSql)+(N))

/* A block of nRowid consecutive rowids assigned to table iRoot */
struct ReplayRowid {
  Pgno iRoot;                     /* Root page of table */
  int nRowid;                     /* Number of rowids in block */
  i64 iFirst;                     /* First rowid in block */
};

/*
** One execution of a prepared statement, from the first sqlite3_step() until
** the statement finishes or is reset.
*/
struct ReplayRun {
  ReplaySql *pSql;                /* SQL text */
  ReplayVar *aVar;                /* Copies of bound parameters */
  int nVar;                       /* Size of aVar[] */
  int nId, nIdAlloc;              /* Used and allocated size of aId[] */
  ReplayRowid *aId;              /* Rowids assigned by this run */
  FastPrng sPrng;                 /* State of db->sPrng when run started */
  sqlite3_stmt *pStmt;            /* Statement, if open within a replay */
  int iId;                        /* Current entry of aId[] during a replay */
  int iIdOff;                     /* Rowids used from aId[iId] */
};

/*
** One or more consecutive calls to sqlite3_step() for a single run. Or, if
** nStep==0, the point at which the application abandoned the run. Or, if
** iRun<0, a point at which the application read one of the counters belonging
** to the database handle, as identified by iRun.
*/
struct ReplayStep {
  int iRun;                       /* Index in ReplayLog.aRun[], or REPLAY_* */
  u32 nStep;                      /* Number of calls to sqlite3_step() */
  i64 iTime;                      /* Current time as seen by SQL functions */
  u64 iDigest;                    /* Digest of all observations so far */
};

/*
** Negative values for ReplayStep.iRun
*/
#define REPLAY_ROWID    (-1)      /* sqlite3_last_insert_rowid() */
#define REPLAY_CHANGES  (-2)      /* sqlite3_total_changes() */

/*
** A statement run by the transaction that returns rows. If bHeld is true then
** no other transaction may run it with the same parameters.
*/
struct ReplayRead {
  u32 iSql;                       /* Vdbe.iReplaySql */
  u16 iQueue;                     /* Index in RowidShm.aQueue[] */
  u8 bHeld;                       /* True if aQueue[iQueue] is held */
  u8 bWaited;                     /* True if it was held by another */
  u8 bSame;                       /* True if the wait made no difference */
  u8 bWritten;                    /* b-trees read were subsequently written */
  u64 mRead;                      /* Vdbe.mReplayRead */
};
#define REPLAY_MXREAD 8

/*
** The log of a single transaction.
*/
struct ReplayLog {
  u8 eState;                      /* REPLAY_* value */
  u8 bDraining;                   /* Rows are being read ahead of COMMIT */
  u8 bReadTxn;                    /* A read transaction has been opened */
  u32 iTx;                        /* Identifies this transaction */
  int nRun, nRunAlloc;            /* Used and allocated size of aRun[] */
  int nStep, nStepAlloc;          /* Used and allocated size of aStep[] */
  ReplayRun *aRun;                /* Statement runs, in order of first step */
  ReplayStep *aStep;              /* Steps, in the order performed */
  ReplaySql *pSql;                /* List of SQL statements */
  ReplayBlock *pBlock;            /* List of blocks of memory */
  i64 iFree;                      /* Offset of free space in pBlock */
  int iCur;                       /* Run now being stepped, or -1 */
  i64 iTime;                      /* Time for the step being replayed */
  i64 nByte;                      /* Approximate size of log in bytes */
  i64 lastRowid;                  /* db->lastRowid when transaction opened */
  i64 nChange;                    /* db->nChange when transaction opened */
  i64 nTotalChange;               /* db->nTotalChange, likewise */
  u64 aKey[2];                    /* Random key for the digest */
  u64 aHash[4];                   /* Digest state */
  i64 nVmStep;                    /* Virtual machine instructions executed */
  u32 iFirstSql;                  /* Vdbe.iReplaySql of first statement run */
  u8 bShortHeld;                  /* True if aQueue[QUEUE_SHORT] is held */
  u8 bSerialHeld;                 /* True if aQueue[QUEUE_SERIAL] is held */
  int nRead;                      /* Used size of aRead[] */
  ReplayRead aRead[REPLAY_MXREAD];/* First few statements that return rows */
  i64 iStart;                     /* When first statement was run, in us */
  int nShort;                     /* Successive transactions that were short */
  int nContend;                   /* Not 0 if there was contention recently */
  i64 usLong;                     /* Duration of longest recent transaction */
  u32 iThread;                    /* Thread that opened the transaction */
};

/*
** Candidate values for ReplayLog.eState
*/
#define REPLAY_RECORD   0    /* Recording statements */
#define REPLAY_ACTIVE   1    /* A replay is underway */
#define REPLAY_LOCKED   2    /* Write lock is held. Recording not required */
#define REPLAY_OFF      3    /* Replay is not possible for this transaction */
#define REPLAY_STALLED  4    /* Rolled back, but the log may be replayed */
#define REPLAY_FAILED   5    /* Rolled back due to a conflict */

/*
** Rows read ahead from a SELECT that was still running when the transaction
** it belongs to was committed or escalated.
*/
struct ReplaySpool {
  int nCol;                       /* Columns per row */
  int nRow;                       /* Number of rows in aMem[] */
  int nAlloc;                     /* Number of rows allocated */
  int iRow;                       /* Next row to return */
  int rc;                         /* Return code following final row */
  Mem *aMem;                      /* Array of nCol*nRow values */
};

/*
** Mix the 64-bit value iVal into the digest. This is SipHash-1-3, keyed with
** random values so that collisions may not be engineered.
*/
#define REPLAY_ROTL(x,b) (((x)<<(b)) | ((x)>>(64-(b))))
static void replaySipRound(u64 *v){
  v[0] += v[1]; v[1] = REPLAY_ROTL(v[1],13); v[1] ^= v[0];
  v[0] = REPLAY_ROTL(v[0],32);
  v[2] += v[3]; v[3] = REPLAY_ROTL(v[3],16); v[3] ^= v[2];
  v[0] += v[3]; v[3] = REPLAY_ROTL(v[3],21); v[3] ^= v[0];
  v[2] += v[1]; v[1] = REPLAY_ROTL(v[1],17); v[1] ^= v[2];
  v[2] = REPLAY_ROTL(v[2],32);
}
static void replayHashInt(u64 *aHash, u64 iVal){
  aHash[3] ^= iVal;
  replaySipRound(aHash);
  aHash[0] ^= iVal;
}
static void replayHashInit(ReplayLog *p){
  p->aHash[0] = p->aKey[0] ^ (((u64)0x736f6d65)<<32 | 0x70736575);
  p->aHash[1] = p->aKey[1] ^ (((u64)0x646f7261)<<32 | 0x6e646f6d);
  p->aHash[2] = p->aKey[0] ^ (((u64)0x6c796765)<<32 | 0x6e657261);
  p->aHash[3] = p->aKey[1] ^ (((u64)0x74656462)<<32 | 0x79746573);
}

/*
** Return a summary of the digest. This is good enough to identify the first
** statement that returned something else. That everything is the same is
** determined by comparing the whole of ReplayLog.aHash[].
*/
static u64 replayHashSummary(ReplayLog *p){
  return p->aHash[0] ^ p->aHash[1] ^ p->aHash[2] ^ p->aHash[3];
}

/*
** Mix a value returned to the application into the digest.
*/
static void replayHashMem(u64 *p, const Mem *pMem){
  int f = pMem->flags;
  if( f & MEM_Null ){
    replayHashInt(p, SQLITE_NULL);
  }else if( f & (MEM_Str|MEM_Blob) ){
    const char *z = pMem->z;
    int n = pMem->n;
    replayHashInt(p, ((u64)n<<8) | (f & MEM_Str ? SQLITE_TEXT : SQLITE_BLOB));
    for(; n>=8; n-=8, z+=8){
      u64 x;
      memcpy(&x, z, 8);
      replayHashInt(p, x);
    }
    if( n>0 ){
      u64 x = 0;
      memcpy(&x, z, n);
      replayHashInt(p, x);
    }
    if( f & MEM_Zero ) replayHashInt(p, pMem->u.nZero);
  }else if( f & (MEM_Int|MEM_IntReal) ){
    replayHashInt(p, (f & MEM_Int) ? SQLITE_INTEGER : SQLITE_FLOAT);
    replayHashInt(p, (u64)pMem->u.i);
  }else{
    u64 x;
    assert( f & MEM_Real );
    memcpy(&x, &pMem->u.r, 8);
    replayHashInt(p, SQLITE_FLOAT);
    replayHashInt(p, x);
  }
}

/*
** Mix everything that the application can observe following a call to
** sqlite3_step() on statement v that returned rc into the digest.
*/
static void replayHashStep(sqlite3 *db, Vdbe *v, int rc){
  u64 *p = db->pReplay->aHash;
  if( rc==SQLITE_ROW ){
    int i;
    replayHashInt(p, ((u64)db->errCode<<32) | v->nResColumn);
    for(i=0; i<v->nResColumn; i++){
      replayHashMem(p, &v->pResultRow[i]);
    }
  }else{
    u64 nChange = v->readOnly ? 0 : (u64)db->nChange;
    replayHashInt(p, ((u64)db->errCode<<32) ^ nChange);
  }
}

/*
** Ensure that array *paArray, which currently has nAlloc entries of sz bytes
** each, is large enough for nReq entries. Return SQLITE_OK if successful, or
** SQLITE_NOMEM otherwise.
*/
static int replayGrow(
  sqlite3 *db,
  void **paArray,
  int *pnAlloc,
  int nReq,
  int sz
){
  if( nReq>*pnAlloc ){
    int nNew = *pnAlloc ? *pnAlloc*2 : 8;
    void *aNew;
    while( nNew<nReq ) nNew = nNew*2;
    aNew = sqlite3DbRealloc(db, *paArray, (u64)nNew*sz);
    if( aNew==0 ) return SQLITE_NOMEM_BKPT;
    *paArray = aNew;
    *pnAlloc = nNew;
  }
  return SQLITE_OK;
}

/*
** Free an array of nMem values.
*/
static void replayFreeMemArray(sqlite3 *db, Mem *aMem, int nMem){
  int i;
  for(i=0; i<nMem; i++) sqlite3VdbeMemRelease(&aMem[i]);
  sqlite3DbFree(db, aMem);
}

/*
** Copy value pFrom to uninitialized object pTo. Unlike sqlite3VdbeMemCopy(),
** the copy never refers to memory belonging to the application.
*/
static int replayMemCopy(sqlite3 *db, Mem *pTo, const Mem *pFrom){
  int rc;
  memset(pTo, 0, sizeof(Mem));
  pTo->flags = MEM_Null;
  pTo->db = db;
  rc = sqlite3VdbeMemCopy(pTo, pFrom);
  if( rc==SQLITE_OK
   && (pTo->flags & (MEM_Str|MEM_Blob))!=0
   && (pTo->flags & (MEM_Static|MEM_Zero))==MEM_Static
  ){
    pTo->flags = (pTo->flags & ~MEM_Static) | MEM_Ephem;
    rc = sqlite3VdbeMemMakeWriteable(pTo);
  }
  return rc;
}

/*
** Allocate nByte bytes that remain valid until the log is cleared.
*/
static void *replayAlloc(sqlite3 *db, i64 nByte){
  ReplayLog *p = db->pReplay;
  void *pRet;
  nByte = ROUND8(nByte);
  if( p->pBlock==0 || p->iFree+nByte>p->pBlock->nByte ){
    i64 nNew = p->pBlock ? p->pBlock->nByte*2 : REPLAY_BLOCKSIZE;
    ReplayBlock *pNew;
    while( nNew<nByte ) nNew = nNew*2;
    pNew = (ReplayBlock*)sqlite3DbMallocRaw(db, sizeof(ReplayBlock)+nNew);
    if( pNew==0 ) return 0;
    pNew->pNext = p->pBlock;
    pNew->nByte = nNew;
    p->pBlock = pNew;
    p->iFree = 0;
  }
  pRet = &((u8*)&p->pBlock[1])[p->iFree];
  p->iFree += nByte;
  p->nByte += nByte;
  return pRet;
}

/*
** Initialize pTo to be a copy of bound parameter pFrom.
*/
static int replayVarCopy(sqlite3 *db, ReplayVar *pTo, const Mem *pFrom){
  int f = pFrom->flags;
  pTo->flags = f & (MEM_Null|MEM_Str|MEM_Int|MEM_Real|MEM_Blob|MEM_Zero);
  pTo->enc = pFrom->enc;
  if( f & (MEM_Str|MEM_Blob) ){
    char *z;
    if( f & MEM_Zero ){
      assert( pFrom->n==0 );
      pTo->n = pFrom->u.nZero;
      return SQLITE_OK;
    }
    z = (char*)replayAlloc(db, pFrom->n);
    if( z==0 ) return SQLITE_NOMEM_BKPT;
    memcpy(z, pFrom->z, pFrom->n);
    pTo->n = pFrom->n;
    pTo->u.z = z;
  }else if( f & MEM_IntReal ){
    pTo->flags = MEM_Real;
    pTo->u.r = (double)pFrom->u.i;
  }else if( f & MEM_Int ){
    pTo->u.i = pFrom->u.i;
  }else{
    pTo->u.r = (f & MEM_Real) ? pFrom->u.r : 0.0;
  }
  return SQLITE_OK;
}

/*
** Bind value pVar to parameter i of statement pStmt.
*/
static int replayVarBind(sqlite3_stmt *pStmt, int i, const ReplayVar *pVar){
  if( pVar->flags & MEM_Null ) return sqlite3_bind_null(pStmt, i);
  if( pVar->flags & MEM_Zero ) return sqlite3_bind_zeroblob(pStmt, i, pVar->n);
  if( pVar->flags & MEM_Str ){
    return sqlite3_bind_text64(pStmt, i, pVar->u.z, (u64)pVar->n,
                               SQLITE_STATIC, pVar->enc);
  }
  if( pVar->flags & MEM_Blob ){
    return sqlite3_bind_blob(pStmt, i, pVar->u.z, pVar->n, SQLITE_STATIC);
  }
  if( pVar->flags & MEM_Int ) return sqlite3_bind_int64(pStmt, i, pVar->u.i);
  return sqlite3_bind_double(pStmt, i, pVar->u.r);
}

/*
** Discard the contents of the log, but not the log itself. Memory that the
** next transaction is likely to need is kept.
*/
static void replayClear(sqlite3 *db, ReplayLog *p){
  ReplayBlock *pBlock = p->pBlock;
  if( pBlock && pBlock->nByte>REPLAY_KEEP ){
    p->pBlock = 0;
  }else if( pBlock ){
    pBlock = pBlock->pNext;
    p->pBlock->pNext = 0;
  }
  while( pBlock ){
    ReplayBlock *pNext = pBlock->pNext;
    sqlite3DbFree(db, pBlock);
    pBlock = pNext;
  }
  if( p->nRunAlloc*(i64)sizeof(ReplayRun)>REPLAY_KEEP ){
    sqlite3DbFree(db, p->aRun);
    p->aRun = 0;
    p->nRunAlloc = 0;
  }
  if( p->nStepAlloc*(i64)sizeof(ReplayStep)>REPLAY_KEEP ){
    sqlite3DbFree(db, p->aStep);
    p->aStep = 0;
    p->nStepAlloc = 0;
  }
  p->iFree = 0;
  p->pSql = 0;
  p->nRun = 0;
  p->nStep = 0;
  p->nByte = 0;
  p->iCur = -1;
}

/*
** Free the log kept for use by the next transaction.
*/
void sqlite3ReplayClose(sqlite3 *db){
  ReplayLog *p = db->pReplayIdle;
  if( p ){
    replayClear(db, p);
    sqlite3DbFree(db, p->pBlock);
    sqlite3DbFree(db, p->aRun);
    sqlite3DbFree(db, p->aStep);
    sqlite3_free(p);
    db->pReplayIdle = 0;
  }
}

static void replayQueueBegin(ReplayLog*);
static void replayQueueEnd(sqlite3*, int bCommit, int bConflict);
static void replayQueueCommit(sqlite3*);
static void replayQueueWrite(ReplayLog*, Vdbe*);
static int replayQueue(sqlite3*, Vdbe*, ReplayRead**, char**);
static void replayQueueResult(sqlite3*, Vdbe*, int, ReplayRead*);

/*
** Return true if the application has registered a callback that would observe
** the individual changes made by a transaction, and so would be confused if
** the changes were made twice.
*/
static int replayIsObserved(sqlite3 *db){
#ifdef SQLITE_ENABLE_PREUPDATE_HOOK
  if( db->xPreUpdateCallback ) return 1;
#endif
  return db->xCommitCallback || db->xRollbackCallback || db->xUpdateCallback;
}

/*
** This is called to open a new transaction. Parameter bExplicit is true for a
** BEGIN CONCURRENT command, or false for an ordinary BEGIN. Return
** CONCURRENT_OPEN if a CONCURRENT transaction should be opened, or
** CONCURRENT_NONE otherwise. Start recording if the transaction may be
** replayed.
*/
int sqlite3ReplayBegin(sqlite3 *db, int bExplicit){
  Btree *pBt = db->aDb[0].pBt;
  ReplayLog *p;

  if( db->pReplay ){
    assert( db->pReplay->eState==REPLAY_ACTIVE );
    return CONCURRENT_OPEN;
  }
  if( (db->flags & SQLITE_Replay)==0
   || db->nVdbeActive>0
   || replayIsObserved(db)
   || (db->openFlags & SQLITE_OPEN_SHAREDCACHE)!=0
   || sqlite3BtreeGetFilename(pBt)[0]==0
  ){
    return bExplicit ? CONCURRENT_OPEN : CONCURRENT_NONE;
  }

  p = db->pReplayIdle;
  if( p==0 ){
    sqlite3BeginBenignMalloc();
    p = (ReplayLog*)sqlite3MallocZero(sizeof(ReplayLog));
    sqlite3EndBenignMalloc();
    if( p==0 ) return CONCURRENT_NONE;
  }
  db->pReplayIdle = 0;
  p->eState = REPLAY_RECORD;
  p->bDraining = 0;
  p->bReadTxn = 0;
  p->iTx = ++db->nReplayTx;
  p->iCur = -1;
  p->lastRowid = db->lastRowid;
  p->nChange = db->nChange;
  p->nTotalChange = db->nTotalChange;
  sqlite3FastRandomness(&db->sPrng, sizeof(p->aKey), p->aKey);
  replayHashInit(p);
  db->pReplay = p;
  replayQueueBegin(p);
  return CONCURRENT_OPEN;
}

/*
** The current transaction has been committed (if bCommit is true) or rolled
** back (if it is false).
*/
void sqlite3ReplayEnd(sqlite3 *db, int bCommit){
  ReplayLog *p = db->pReplay;
  if( p==0 || p->eState!=REPLAY_ACTIVE ){
    sqlite3RowidSeqEnd(db, bCommit);
    if( p ){
      replayQueueEnd(db, bCommit, 0);
      replayClear(db, p);
      db->pReplayIdle = p;
      db->pReplay = 0;
    }
  }
}

/*
** The application has done something that may not be replayed, and which it
** is too late to prevent. If the transaction does encounter a conflict, then
** SQLITE_BUSY_SNAPSHOT will be returned.
*/
void sqlite3ReplayDisable(sqlite3 *db){
  ReplayLog *p = db->pReplay;
  if( p && p->eState==REPLAY_RECORD && db->nVdbeExec==0 ){
    replayClear(db, p);
    p->eState = REPLAY_OFF;
  }
}

/*
** There is not enough memory to extend the log. This is not an error, as the
** transaction may still be committed so long as there is no conflict.
*/
static void replayOom(sqlite3 *db){
  sqlite3OomClear(db);
  sqlite3ReplayDisable(db);
}

/*
** Return the time to be used by the statement about to be executed, or zero
** if it should use the current time.
*/
i64 sqlite3ReplayTime(sqlite3 *db){
  ReplayLog *p = db->pReplay;
  return (p->eState==REPLAY_ACTIVE && db->nVdbeExec==1) ? p->iTime : 0;
}

/*
** Mix the value of the counter identified by eCounter into the digest.
*/
static void replayHashCounter(sqlite3 *db, int eCounter){
  ReplayLog *p = db->pReplay;
  if( eCounter==REPLAY_ROWID ){
    replayHashInt(p->aHash, (u64)db->lastRowid);
  }else{
    replayHashInt(p->aHash, (u64)(db->nTotalChange - p->nTotalChange));
  }
}

/*
** The application has read the last insert rowid or, if bChanges is true, the
** total number of changes.
*/
void sqlite3ReplayObserve(sqlite3 *db, int bChanges){
  ReplayLog *p = db->pReplay;
  int eCounter = bChanges ? REPLAY_CHANGES : REPLAY_ROWID;
  if( p->eState==REPLAY_RECORD && db->nVdbeExec==0 ){
    if( p->nStep>0 && p->aStep[p->nStep-1].iRun==eCounter ) return;
    if( replayGrow(db, (void**)&p->aStep, &p->nStepAlloc, p->nStep+1,
                   sizeof(ReplayStep))
    ){
      replayOom(db);
    }else{
      ReplayStep *pStep = &p->aStep[p->nStep++];
      replayHashCounter(db, eCounter);
      pStep->iRun = eCounter;
      pStep->nStep = 0;
      pStep->iTime = 0;
      pStep->iDigest = replayHashSummary(p);
      p->nByte += sizeof(ReplayStep);
    }
  }
}

/*
** Append an entry to ReplayLog.aStep[], or extend the last one.
*/
static int replayAddStep(sqlite3 *db, int iRun, u32 nStep, i64 iTime){
  ReplayLog *p = db->pReplay;
  ReplayStep *pStep = p->nStep ? &p->aStep[p->nStep-1] : 0;
  if( pStep==0 || nStep==0 || pStep->nStep==0
   || pStep->iRun!=iRun || pStep->iTime!=iTime
  ){
    int rc = replayGrow(db, (void**)&p->aStep, &p->nStepAlloc, p->nStep+1,
                        sizeof(ReplayStep));
    if( rc ) return rc;
    pStep = &p->aStep[p->nStep++];
    pStep->iRun = iRun;
    pStep->nStep = 0;
    pStep->iTime = iTime;
    p->nByte += sizeof(ReplayStep);
  }
  pStep->nStep += nStep;
  pStep->iDigest = replayHashSummary(p);
  return SQLITE_OK;
}

/*
** Statement v, which has not run to completion, is being reset.
*/
void sqlite3ReplayAbandon(Vdbe *v){
  sqlite3 *db = v->db;
  ReplayLog *p = db->pReplay;
  if( p->eState==REPLAY_RECORD && v->iReplayTx==p->iTx && v->iReplayRun>=0 ){
    if( replayAddStep(db, v->iReplayRun, 0, 0) ) replayOom(db);
    v->iReplayRun = -1;
  }
}

/*
** Statement v is about to start running. Add an entry for it to the log.
*/
static int replayAddRun(sqlite3 *db, Vdbe *v){
  ReplayLog *p = db->pReplay;
  ReplayRun *pRun;
  int rc = SQLITE_OK;
  int i;

  if( v->iReplayTx!=p->iTx ){
    int nSql = sqlite3Strlen30(v->zSql);
    ReplaySql *pSql;
    pSql = (ReplaySql*)replayAlloc(db, SZ_REPLAYSQL(nSql+1));
    if( pSql==0 ) return SQLITE_NOMEM_BKPT;
    pSql->pStmt = 0;
    pSql->prepFlags = v->prepFlags & SQLITE_PREPARE_MASK;
    memcpy(pSql->zSql, v->zSql, nSql+1);
    pSql->pNext = p->pSql;
    p->pSql = pSql;
    v->iReplayTx = p->iTx;
    v->pReplaySql = pSql;
  }

  rc = replayGrow(db, (void**)&p->aRun, &p->nRunAlloc, p->nRun+1,
                  sizeof(ReplayRun));
  if( rc ) return rc;
  pRun = &p->aRun[p->nRun];
  memset(pRun, 0, sizeof(ReplayRun));
  pRun->pSql = v->pReplaySql;
  pRun->sPrng = db->sPrng;
  p->nByte += sizeof(ReplayRun);
  if( v->nVar>0 ){
    pRun->aVar = (ReplayVar*)replayAlloc(db, (i64)v->nVar*sizeof(ReplayVar));
    if( pRun->aVar==0 ) return SQLITE_NOMEM_BKPT;
    for(i=0; rc==SQLITE_OK && i<v->nVar; i++){
      rc = replayVarCopy(db, &pRun->aVar[i], &v->aVar[i]);
    }
    pRun->nVar = v->nVar;
  }
  v->iReplayRun = p->nRun++;
  return rc;
}

/*
** Return true if statement v may be recorded. A statement that may not be
** must be run by a transaction that holds the write lock.
*/
static int replayIsRecordable(Vdbe *v){
  int i;
  if( v->bWriteLock || (v->prepFlags & SQLITE_PREPARE_SAVESQL)==0 ) return 0;
  for(i=0; i<v->nVar; i++){
    const int mask = MEM_Null|MEM_Term|MEM_Subtype;
    if( (v->aVar[i].flags & mask)==mask ) return 0;   /* A bound pointer */
  }
  return 1;
}

/*
** Prepare statement pRun and bind values to it.
*/
static int replayOpenRun(sqlite3 *db, ReplayRun *pRun){
  int rc = SQLITE_OK;
  int i;
  pRun->pStmt = pRun->pSql->pStmt;
  pRun->pSql->pStmt = 0;
  pRun->iId = 0;
  pRun->iIdOff = 0;
  if( pRun->pStmt==0 ){
    rc = sqlite3_prepare_v3(db, pRun->pSql->zSql, -1, pRun->pSql->prepFlags,
                            &pRun->pStmt, 0);
  }
  for(i=0; rc==SQLITE_OK && i<pRun->nVar; i++){
    rc = replayVarBind(pRun->pStmt, i+1, &pRun->aVar[i]);
  }
  db->sPrng = pRun->sPrng;
  return rc;
}

/*
** Finish with the statement belonging to pRun.
*/
static void replayCloseRun(ReplayRun *pRun){
  sqlite3_reset(pRun->pStmt);
  if( pRun->pSql->pStmt ){
    sqlite3_finalize(pRun->pStmt);
  }else{
    pRun->pSql->pStmt = pRun->pStmt;
  }
  pRun->pStmt = 0;
}

/*
** Run all recorded statements. Return SQLITE_OK if the application would not
** be able to tell the difference, or SQLITE_BUSY_SNAPSHOT if it would. In the
** latter case leave an error message in *pzErr. Any other error code
** indicates that the statements could not be run.
*/
static int replayStatements(sqlite3 *db, char **pzErr){
  ReplayLog *p = db->pReplay;
  ReplaySql *pSql;
  const char *zBad = 0;
  u64 aHash[4];
  int rc = SQLITE_OK;
  int i;

  memcpy(aHash, p->aHash, sizeof(aHash));
  replayHashInit(p);
  for(i=0; rc==SQLITE_OK && i<p->nStep; i++){
    ReplayStep *pStep = &p->aStep[i];
    if( pStep->iRun<0 ){
      replayHashCounter(db, pStep->iRun);
      if( replayHashSummary(p)!=pStep->iDigest ){
        zBad = pStep->iRun==REPLAY_ROWID ? "last_insert_rowid()"
                                         : "total_changes()";
        rc = SQLITE_BUSY_SNAPSHOT;
      }
    }else{
      ReplayRun *pRun = &p->aRun[pStep->iRun];
      if( pStep->nStep==0 ){
        if( pRun->pStmt ) replayCloseRun(pRun);
      }else{
        int rcStep = SQLITE_ROW;
        u32 n;
        p->iCur = pStep->iRun;
        if( pRun->pStmt==0 ) rc = replayOpenRun(db, pRun);
        if( rc==SQLITE_OK ){
          p->iTime = pStep->iTime;
          for(n=0; n<pStep->nStep && rcStep==SQLITE_ROW; n++){
            rcStep = sqlite3_step(pRun->pStmt);
            replayHashStep(db, (Vdbe*)pRun->pStmt, rcStep);
          }
          if( n<pStep->nStep || replayHashSummary(p)!=pStep->iDigest ){
            rc = rcStep;
          }
        }
        if( rc!=SQLITE_OK ){
          int mrc = rc & 0xff;
          if( mrc!=SQLITE_NOMEM && mrc!=SQLITE_IOERR && mrc!=SQLITE_FULL
           && mrc!=SQLITE_CORRUPT && mrc!=SQLITE_INTERRUPT
          ){
            rc = SQLITE_BUSY_SNAPSHOT;
          }
          zBad = pRun->pSql->zSql;
        }
        if( rcStep!=SQLITE_ROW && pRun->pStmt ) replayCloseRun(pRun);
        p->iCur = -1;
      }
    }
    if( db->autoCommit && rc==SQLITE_OK ){
      zBad = "ROLLBACK";
      rc = SQLITE_BUSY_SNAPSHOT;
    }
  }

  if( rc==SQLITE_OK && memcmp(aHash, p->aHash, sizeof(aHash))!=0 ){
    zBad = "the transaction";
    rc = SQLITE_BUSY_SNAPSHOT;
  }

  if( rc==SQLITE_BUSY_SNAPSHOT ){
    *pzErr = sqlite3_mprintf("transaction conflict: another connection has "
        "changed the result of: %.200s", zBad);
  }
  for(i=0; i<p->nRun; i++){
    if( p->aRun[i].pStmt ) replayCloseRun(&p->aRun[i]);
  }
  for(pSql=p->pSql; pSql; pSql=pSql->pNext){
    sqlite3_finalize(pSql->pStmt);
    pSql->pStmt = 0;
  }
  return rc;
}

/*
** Run SQL statement zSql. Return an extended error code. If an error occurs
** and pzErr is not NULL, set *pzErr to point to an error message.
*/
static int replayExec(sqlite3 *db, const char *zSql, char **pzErr){
  return sqlite3_exec(db, zSql, 0, 0, pzErr) ? db->errCode : SQLITE_OK;
}

/*
** Values for the second parameter of replayTransaction()
*/
#define REPLAY_ESCALATE 0    /* Hold the write lock */
#define REPLAY_COMMIT   1    /* As above, then COMMIT */
#define REPLAY_REFRESH  2    /* Use the latest snapshot, and keep recording */

/*
** Roll back the current transaction and run it again. Parameter eMode
** determines what sort of transaction it is afterwards.
**
** SQLITE_OK is returned if successful. Otherwise:
**
**   SQLITE_BUSY:           The write lock could not be obtained. The
**                          operation may be attempted again.
**
**   SQLITE_BUSY_SNAPSHOT:  There is a conflict. The application must ROLLBACK.
**
**   Other errors:          As for SQLITE_BUSY_SNAPSHOT, unless the error is
**                          the result of the COMMIT. In that case the
**                          transaction is still open.
**
** If an error occurs then *pzErr may be set to point to an error message,
** which the caller must eventually free using sqlite3_free().
*/
static int replayTransaction(sqlite3 *db, int eMode, char **pzErr){
  ReplayLog *p = db->pReplay;
  FastPrng sPrng;
  u8 mTrace = db->mTrace;
  int rc;
#ifndef SQLITE_OMIT_AUTHORIZATION
  sqlite3_xauth xAuth = db->xAuth;
  db->xAuth = 0;
#endif

  assert( p->eState==REPLAY_RECORD || p->eState==REPLAY_STALLED );
  assert( db->nVdbeActive==0 );
  assert( db->autoCommit==0 );
  p->eState = REPLAY_ACTIVE;
  db->mTrace = 0;

  rc = replayExec(db, "ROLLBACK", 0);
  if( rc==SQLITE_OK ){
    rc = replayExec(db, eMode==REPLAY_REFRESH ? "BEGIN CONCURRENT"
                                              : "BEGIN IMMEDIATE", pzErr);
  }
#ifndef SQLITE_OMIT_AUTHORIZATION
  db->xAuth = xAuth;
#endif
  if( rc!=SQLITE_OK ){
    db->autoCommit = 0;
    p->eState = REPLAY_STALLED;
    if( p->nStep==0 ){
      db->eConcurrent = CONCURRENT_OPEN;
      p->eState = REPLAY_RECORD;
    }
  }else{
    int bDone = 0;
    memcpy(&sPrng, &db->sPrng, sizeof(sPrng));
    db->lastRowid = p->lastRowid;
    db->nChange = p->nChange;
    db->nTotalChange = p->nTotalChange;
    rc = replayStatements(db, pzErr);
    memcpy(&db->sPrng, &sPrng, sizeof(sPrng));
    if( rc==SQLITE_OK && eMode==REPLAY_REFRESH ){
      p->eState = REPLAY_RECORD;
    }else if( rc==SQLITE_OK ){
      if( eMode==REPLAY_COMMIT ){
#ifndef SQLITE_OMIT_AUTHORIZATION
        db->xAuth = 0;
#endif
        rc = replayExec(db, "COMMIT", pzErr);
#ifndef SQLITE_OMIT_AUTHORIZATION
        db->xAuth = xAuth;
#endif
      }
      p->eState = REPLAY_LOCKED;
      bDone = (db->autoCommit!=0);
      if( bDone ){
        sqlite3ReplayEnd(db, rc==SQLITE_OK);
      }else{
        replayClear(db, p);
      }
      if( rc==SQLITE_OK ) db->aReplayStat[eMode==REPLAY_COMMIT ? 0 : 1]++;
    }else{
      if( db->autoCommit==0 ) replayExec(db, "ROLLBACK", 0);
      sqlite3RowidSeqEnd(db, 0);
      replayQueueEnd(db, 0, rc==SQLITE_BUSY_SNAPSHOT);
      replayClear(db, p);
      db->autoCommit = 0;
      p->eState = REPLAY_FAILED;
      if( rc==SQLITE_BUSY_SNAPSHOT ) db->aReplayStat[2]++;
    }
  }
  db->mTrace = mTrace;
  return rc;
}

/*
** Append the current row of statement v to the spool. Add the number of bytes
** used to *pnByte.
*/
static int replaySpoolRow(Vdbe *v, ReplaySpool *pSpool, i64 *pnByte){
  sqlite3 *db = v->db;
  int rc = SQLITE_OK;
  int i;
  if( pSpool->nRow>=pSpool->nAlloc ){
    int nNew = pSpool->nAlloc ? pSpool->nAlloc*2 : 8;
    Mem *aNew = (Mem*)sqlite3DbRealloc(db, pSpool->aMem,
                                       (u64)nNew*pSpool->nCol*sizeof(Mem));
    if( aNew==0 ) return SQLITE_NOMEM_BKPT;
    pSpool->aMem = aNew;
    pSpool->nAlloc = nNew;
  }
  for(i=0; i<pSpool->nCol; i++){
    Mem *pMem = &pSpool->aMem[pSpool->nRow*pSpool->nCol+i];
    int rc2 = replayMemCopy(db, pMem, &v->pResultRow[i]);
    if( rc==SQLITE_OK ) rc = rc2;
    *pnByte += sizeof(Mem) + pMem->szMalloc;
  }
  pSpool->nRow++;
  return rc;
}

/*
** Free the spool belonging to statement v, if any.
*/
void sqlite3ReplaySpoolFree(Vdbe *v){
  ReplaySpool *pSpool = v->pReplaySpool;
  if( pSpool ){
    replayFreeMemArray(v->db, pSpool->aMem, pSpool->nRow*pSpool->nCol);
    sqlite3DbFree(v->db, pSpool);
    v->pReplaySpool = 0;
  }
}

/*
** Statement v has a spool. If there is a row remaining then make it the
** current row, set *pRc to SQLITE_ROW and return true. Otherwise free the
** spool. Return true with *pRc set to the final result of the statement if
** it is finished, or false if it needs to continue running.
*/
int sqlite3ReplaySpoolNext(Vdbe *v, int *pRc){
  ReplaySpool *pSpool = v->pReplaySpool;
  if( pSpool->iRow<pSpool->nRow ){
    v->pResultRow = &pSpool->aMem[pSpool->iRow*pSpool->nCol];
    pSpool->iRow++;
    v->db->errCode = SQLITE_ROW;
    *pRc = SQLITE_ROW;
    return 1;
  }
  v->pResultRow = 0;
  *pRc = pSpool->rc;
  sqlite3ReplaySpoolFree(v);
  return v->eVdbeState!=VDBE_RUN_STATE;
}

/*
** The transaction is about to be committed or escalated, neither of which is
** possible while SELECT statements are running. Run each of them to
** completion, saving the remaining rows for the application to read later.
**
** This is a best effort. If it is not possible to finish all statements then
** some are left running.
**
** Parameter pVdbe is the statement about to be run.
*/
static void replayDrain(sqlite3 *db, Vdbe *pVdbe, int bCommit){
  ReplayLog *p = db->pReplay;
  Vdbe *v;
  if( db->nVdbeActive==0 || db->nVdbeWrite>0 ) return;
  p->bDraining = (u8)bCommit;
  for(v=db->pVdbe; v; v=v->pVNext){
    ReplaySpool *pSpool;
    i64 nByte = 0;
    int rc = SQLITE_ROW;
    if( v->eVdbeState!=VDBE_RUN_STATE || v->pResultRow==0 ) continue;
    if( v->iReplayTx!=p->iTx ) continue;  /* Belongs to a virtual table */
    pSpool = (ReplaySpool*)sqlite3DbMallocZero(db, sizeof(ReplaySpool));
    if( pSpool==0 ) break;
    assert( v->pReplaySpool==0 );
    pSpool->nCol = v->nResColumn;
    do{
      rc = replaySpoolRow(v, pSpool, &nByte);
      if( rc!=SQLITE_OK || nByte>=SQLITE_REPLAY_LIMIT ) break;
      rc = sqlite3_step((sqlite3_stmt*)v);
    }while( rc==SQLITE_ROW );
    pSpool->rc = rc;
    pSpool->iRow = 1;
    v->pReplaySpool = pSpool;
    v->pResultRow = pSpool->aMem;
  }
  p->bDraining = 0;

  /* Virtual tables are permitted to leave statements running until xSync */
  if( db->nVdbeActive>0 && pVdbe ) (void)sqlite3VtabSync(db, pVdbe);
}

/*
** Set the result of statement v, which has not been run, to rc.
*/
static int replayError(Vdbe *v, int rc, const char *zErr){
  sqlite3 *db = v->db;
  sqlite3_reset((sqlite3_stmt*)v);
  sqlite3ErrorWithMsg(db, rc, zErr ? "%s" : 0, zErr);
  if( zErr ) v->zErrMsg = sqlite3DbStrDup(db, zErr);
  v->rc = rc;
  return rc & db->errMask;
}

/*
** Arrange for the current transaction to hold the write lock. Parameter v is
** the statement that requires this. It may be NULL, in which case the
** transaction is not escalated if it has a virtual table that is busy.
*/
static int replayEscalate(sqlite3 *db, Vdbe *v, char **pzErr){
  replayDrain(db, v, 0);
  if( db->nVdbeActive>0 || replayIsObserved(db) ){
    sqlite3ReplayDisable(db);
    return SQLITE_OK;
  }
  return replayTransaction(db, REPLAY_ESCALATE, pzErr);
}

/*
** Return true if a transaction of type eTxn or greater is open on any
** database file.
*/
static int replayHasTxn(sqlite3 *db, int eTxn){
  int i;
  for(i=0; i<db->nDb; i++){
    if( i!=1 && db->aDb[i].pBt && sqlite3BtreeTxnState(db->aDb[i].pBt)>=eTxn ){
      return 1;
    }
  }
  return 0;
}

/*
** The application is about to use an interface that accesses the content of
** the database other than by running an SQL statement. Parameter bWrite is
** true if it might modify the database.
*/
int sqlite3ReplayDirectAccess(sqlite3 *db, int bWrite){
  int rc = SQLITE_OK;
  ReplayLog *p = db->pReplay;
  if( p && db->nVdbeExec==0 ){
    char *zErr = 0;
    if( p->eState==REPLAY_FAILED ){
      rc = SQLITE_BUSY_SNAPSHOT;
    }else if( p->eState==REPLAY_STALLED
     || (p->eState==REPLAY_RECORD
         && (bWrite || replayHasTxn(db, SQLITE_TXN_WRITE)))
    ){
      rc = replayEscalate(db, 0, &zErr);
    }else{
      sqlite3ReplayDisable(db);
    }
    if( rc ) sqlite3ErrorWithMsg(db, rc, zErr ? "%s" : 0, zErr);
    sqlite3_free(zErr);
  }
  return rc;
}

/*
** Return true if the log, along with those modified pages that may not be
** written to disk until the transaction is committed, is too large.
*/
static int replayIsTooLarge(sqlite3 *db){
  i64 nByte = db->pReplay->nByte;
  int i;
  for(i=0; i<db->nDb; i++){
    if( i!=1 && db->aDb[i].pBt ){
      nByte += sqlite3PagerOverflow(sqlite3BtreePager(db->aDb[i].pBt));
    }
  }
  return nByte>SQLITE_REPLAY_LIMIT;
}

/*
** Statement v is a COMMIT.
*/
static int replayCommit(sqlite3 *db, Vdbe *v){
  ReplayLog *p = db->pReplay;
  int rc = SQLITE_BUSY;
  int bReplay = (p->eState==REPLAY_STALLED);
  if( !bReplay ){
    replayDrain(db, v, 1);
    replayQueueCommit(db);
    rc = sqlite3VdbeStep(v);
    bReplay = (rc & 0xff)==SQLITE_BUSY
           && v->rc==SQLITE_BUSY_SNAPSHOT
           && p->eState==REPLAY_RECORD
           && !replayIsObserved(db);
    if( bReplay || db->busyHandler.nBusy>0 ) p->nContend = QUEUE_NCONTEND;
  }
  if( bReplay ){
    char *zErr = 0;
    sqlite3_reset((sqlite3_stmt*)v);
    assert( db->nVdbeActive==0 );
    rc = replayTransaction(db, REPLAY_COMMIT, &zErr);
    if( rc==SQLITE_OK ){
      sqlite3Error(db, SQLITE_OK);
      db->errCode = SQLITE_DONE;
      rc = SQLITE_DONE;
    }else{
      rc = replayError(v, rc, zErr);
    }
    sqlite3_free(zErr);
  }
  return rc;
}

/*
** This is called in place of sqlite3VdbeStep() for statements run by the
** application (not those run by SQLite itself while executing some other
** statement) if db->pReplay is not NULL.
*/
int sqlite3ReplayStep(Vdbe *v){
  sqlite3 *db = v->db;
  ReplayLog *p = db->pReplay;
  ReplayRead *pRead = 0;
  int bReadTxn;
  u32 nVmStep;
  int rc = SQLITE_OK;
  char *zErr = 0;

  if( p->eState==REPLAY_ACTIVE || db->init.busy || v->pReplaySpool ){
    return sqlite3VdbeStep(v);
  }
  if( v->eTxnCtrl==VDBE_TXN_ROLLBACK || v->eTxnCtrl==VDBE_TXN_BEGIN ){
    return sqlite3VdbeStep(v);
  }
  if( p->nRead>0 && v->readOnly==0 ) replayQueueWrite(p, v);
  if( p->eState==REPLAY_FAILED ){
    return replayError(v, SQLITE_BUSY_SNAPSHOT,
        "transaction conflict: ROLLBACK is required");
  }
  if( v->eTxnCtrl==VDBE_TXN_COMMIT && p->eState!=REPLAY_LOCKED ){
    return replayCommit(db, v);
  }
  if( p->eState==REPLAY_LOCKED || p->bDraining ){
    return sqlite3VdbeStep(v);
  }
  if( p->eState==REPLAY_OFF ){
    v->iReplayTx = p->iTx;
    v->iReplayRun = -1;
    return sqlite3VdbeStep(v);
  }

  if( p->bReadTxn==0 ) p->bReadTxn = (u8)replayHasTxn(db, SQLITE_TXN_READ);
  bReadTxn = p->bReadTxn;
  if( v->eVdbeState!=VDBE_RUN_STATE ){
    int bEscalate = 0;
    if( p->eState==REPLAY_STALLED || !replayIsRecordable(v) ){
      bEscalate = 1;
    }else if( (p->nRun & 15)==15 && replayIsTooLarge(db) ){
      if( replayHasTxn(db, SQLITE_TXN_WRITE) ){
        bEscalate = 1;
      }else{
        sqlite3ReplayDisable(db);
        return sqlite3ReplayStep(v);
      }
    }
    if( bEscalate ){
      sqlite3_reset((sqlite3_stmt*)v);
      rc = replayEscalate(db, v, &zErr);
      rc = rc ? replayError(v, rc, zErr) : sqlite3VdbeStep(v);
      sqlite3_free(zErr);
      return rc;
    }
    if( v->eVdbeState==VDBE_HALT_STATE ) sqlite3_reset((sqlite3_stmt*)v);
    rc = replayQueue(db, v, &pRead, &zErr);
    if( rc!=SQLITE_OK || p->eState!=REPLAY_RECORD ){
      rc = rc ? replayError(v, rc, zErr) : sqlite3VdbeStep(v);
      sqlite3_free(zErr);
      return rc;
    }
    if( replayAddRun(db, v) ){
      replayOom(db);
      return sqlite3ReplayStep(v);
    }
  }

  p->iCur = v->iReplayRun;
  nVmStep = v->aCounter[SQLITE_STMTSTATUS_VM_STEP];
  rc = sqlite3VdbeStep(v);
  if( db->pReplay!=p ) return rc;
  p->iCur = -1;
  p->nVmStep += v->aCounter[SQLITE_STMTSTATUS_VM_STEP] - nVmStep;
  if( pRead ) replayQueueResult(db, v, rc, pRead);
  if( p->eState!=REPLAY_RECORD ) return rc;

  if( (rc & 0xff)==SQLITE_BUSY && bReadTxn && v->readOnly==0
   && v->iReplayRun==p->nRun-1
  ){
    /* This statement was unable to upgrade the read transaction to a write
    ** transaction, and no amount of waiting will change that. */
    p->nRun--;
    v->iReplayRun = -1;
    sqlite3_reset((sqlite3_stmt*)v);
    rc = replayEscalate(db, v, &zErr);
    rc = rc ? replayError(v, rc, zErr) : sqlite3VdbeStep(v);
    sqlite3_free(zErr);
    return rc;
  }

  replayHashStep(db, v, rc);
  if( replayAddStep(db, v->iReplayRun, 1, v->iCurrentTime) ){
    replayOom(db);
  }
  if( rc!=SQLITE_ROW ) v->iReplayRun = -1;
  return rc;
}

/*
** Return a value that identifies this process, or 0 if that is not possible.
** The least significant 22 bits are the process id. Those above identify the
** namespace that the process id belongs to.
*/
static u32 queueProcess(void){
#if REPLAY_QUEUE
  struct stat sStat;
  u32 iNs = 0;
  if( stat("/proc/self/ns/pid", &sStat)==0 ) iNs = (u32)sStat.st_ino;
  return ((iNs*0x9E3779B1) & 0xffc00000) | ((u32)getpid() & 0x3fffff);
#else
  return 0;
#endif
}

/**************************************************************************
** Rowid allocation.
**
** Shared memory contains an array of ROWID_NSLOT RowidSlot structures. The
** slot used by a table is determined by its root page number. If two tables
** that are in use at the same time map to the same slot, the only consequence
** is that there are gaps in the sequence of rowids.
**
** The "<database>-ids" file is empty. It exists because shared memory has to
** belong to a file, and so that the last user, which is the one able to obtain
** an EXCLUSIVE lock, can be identified. All others hold a SHARED lock.
*/

/* The largest number of rowids reserved by a single request */
#define ROWID_MXBATCH 1024

/*
** Obtain a lock of type eLock on the "-ids" file. All locks other than SHARED
** are held for a very short time only, so if the lock is not available then
** wait for it.
*/
static int rowidLock(sqlite3 *db, sqlite3_file *fd, int eLock){
  int nTry = 0;
  int rc;
  while( (rc = sqlite3OsLock(fd, eLock))==SQLITE_BUSY && nTry++<1000 ){
    sqlite3OsSleep(db->pVfs, 20);
  }
  return rc;
}

/*
** Lock and return the slot for table iRoot. The caller must subsequently call
** rowidSlotRelease().
**
** A slot is only ever locked for a few instructions. If it remains locked then
** the process that locked it has died, in which case take over the lock.
*/
static RowidSlot *rowidSlotAcquire(sqlite3 *db, RowidSeq *pSeq, Pgno iRoot){
  RowidSlot *pSlot = &pSeq->pShm->aSlot[iRoot%ROWID_NSLOT];
#if SQLITE_ATOMIC_INTRINSICS
  int nTry = 0;
  while( __atomic_exchange_n(&pSlot->bLock, 1, __ATOMIC_ACQUIRE) ){
    if( ++nTry>200 ) break;
    if( nTry>100 ) sqlite3OsSleep(db->pVfs, 20);
  }
#else
  int nTry = 0;
  while( nTry++<1000 && sqlite3OsShmLock(pSeq->fd, 0, 1,
                              SQLITE_SHM_LOCK|SQLITE_SHM_EXCLUSIVE)!=SQLITE_OK
  ){
    sqlite3OsSleep(db->pVfs, 20);
  }
#endif
  return pSlot;
}

/*
** Unlock slot pSlot.
*/
static void rowidSlotRelease(RowidSeq *pSeq, RowidSlot *pSlot){
#if SQLITE_ATOMIC_INTRINSICS
  __atomic_store_n(&pSlot->bLock, 0, __ATOMIC_RELEASE);
#else
  sqlite3OsShmLock(pSeq->fd, 0, 1, SQLITE_SHM_UNLOCK|SQLITE_SHM_EXCLUSIVE);
#endif
}

/*
** File pSeq->fd is a newly opened "-ids" file. Obtain a SHARED lock on it and
** map the shared memory. If there are no other users then the VFS discards any
** content left behind by a process that did not exit cleanly.
*/
static int rowidSeqInit(sqlite3 *db, RowidSeq *pSeq){
  int rc = rowidLock(db, pSeq->fd, SHARED_LOCK);
  assert( sizeof(RowidShm)==ROWID_SHMSIZE );
  if( rc==SQLITE_OK ){
    if( pSeq->fd->pMethods->iVersion<2 ){
      rc = SQLITE_CANTOPEN;
    }else{
      void volatile *pShm = 0;
      int nTry = 0;
      /* This is busy while another process is initializing the memory */
      while( (rc = sqlite3OsShmMap(pSeq->fd, 0, ROWID_SHMSIZE, 1, &pShm))
                ==SQLITE_BUSY && nTry++<1000
      ){
        sqlite3OsSleep(db->pVfs, 20);
      }
      pSeq->pShm = (RowidShm*)pShm;
      if( rc==SQLITE_OK && pShm==0 ) rc = SQLITE_CANTOPEN;
      pSeq->iProcess = queueProcess();
    }
    if( rc!=SQLITE_OK ){
      sqlite3OsShmUnmap(pSeq->fd, 0);
      sqlite3OsUnlock(pSeq->fd, NO_LOCK);
    }
  }
  return rc;
}

/*
** Open the "-ids" file for database iDb, if this has not already been
** attempted. Return NULL if the file is not available.
*/
static RowidSeq *rowidSeqOpen(sqlite3 *db, int iDb){
  Db *pDb = &db->aDb[iDb];
  RowidSeq *pSeq = pDb->pRowidSeq;
  if( pSeq==0 ){
    const char *zDb = sqlite3BtreeGetFilename(pDb->pBt);
    sqlite3_vfs *pVfs = sqlite3PagerVfs(sqlite3BtreePager(pDb->pBt));
    char *zName;
    sqlite3BeginBenignMalloc();
    zName = sqlite3_mprintf("%s-ids", zDb);
    pSeq = (RowidSeq*)sqlite3DbMallocZero(db, sizeof(RowidSeq));
    if( pSeq && zName ){
      const int flags = SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE
                      | SQLITE_OPEN_MAIN_DB;
      pSeq->zFile = sqlite3_create_filename(zName, "", "", 0, 0);
      if( pSeq->zFile
       && sqlite3OsOpenMalloc(pVfs, pSeq->zFile, &pSeq->fd, flags, 0)
            ==SQLITE_OK
       && rowidSeqInit(db, pSeq)!=SQLITE_OK
      ){
        sqlite3OsCloseFree(pSeq->fd);
        pSeq->fd = 0;
      }
    }
    sqlite3_free(zName);
    sqlite3EndBenignMalloc();
    pDb->pRowidSeq = pSeq;
  }
  return (pSeq && pSeq->fd) ? pSeq : 0;
}

/*
** Close the "-ids" file belonging to pDb. Delete it if there are no other
** users.
*/
void sqlite3RowidSeqClose(sqlite3 *db, Db *pDb){
  RowidSeq *pSeq = pDb->pRowidSeq;
  if( pSeq ){
    assert( pSeq->nRange==0 );
    if( pSeq->fd ){
      int bLast = sqlite3OsLock(pSeq->fd, EXCLUSIVE_LOCK)==SQLITE_OK;
      sqlite3OsShmUnmap(pSeq->fd, bLast);
      if( bLast ){
        sqlite3OsDelete(sqlite3PagerVfs(sqlite3BtreePager(pDb->pBt)),
                        pSeq->zFile, 0);
      }
      sqlite3OsUnlock(pSeq->fd, NO_LOCK);
      sqlite3OsCloseFree(pSeq->fd);
    }
    sqlite3_free_filename(pSeq->zFile);
    sqlite3DbFree(db, pSeq->aRange);
    sqlite3DbFree(db, pSeq);
    pDb->pRowidSeq = 0;
  }
}

/*
** The current transaction has ended. Return any unused rowids.
*/
void sqlite3RowidSeqEnd(sqlite3 *db, int bCommit){
  int iDb;
  for(iDb=0; iDb<db->nDb; iDb++){
    RowidSeq *pSeq = db->aDb[iDb].pRowidSeq;
    int i;
    if( pSeq==0 || pSeq->nRange==0 ) continue;
    for(i=0; i<pSeq->nRange; i++){
      RowidRange *pRange = &pSeq->aRange[i];
      if( pRange->bOpen || !bCommit ){
        RowidSlot *pSlot = rowidSlotAcquire(db, pSeq, pRange->iRoot);
        if( pRange->bOpen && pSlot->nOpen>0 ) pSlot->nOpen--;
        if( pSlot->iNext==pRange->iEnd ){
          pSlot->iNext = bCommit ? pRange->iUnused : pRange->iFirst;
        }
        if( bCommit ){
          u32 iChange;
          iChange = sqlite3PagerWalChange(sqlite3BtreePager(db->aDb[iDb].pBt));
          if( (int)(iChange - pSlot->iChange)>0 ) pSlot->iChange = iChange;
        }
        rowidSlotRelease(pSeq, pSlot);
      }
    }
    pSeq->nRange = 0;
  }
}

/*
** Reserve a range of rowids for table iRoot of database iDb. None may be
** smaller than iMin. Return NULL if this is not possible.
*/
static RowidRange *rowidReserve(sqlite3 *db, int iDb, Pgno iRoot, i64 iMin){
  RowidSeq *pSeq;
  RowidRange *pRange = 0;
  RowidSlot *pSlot;
  u32 iChange;
  int i;
  int nBatch;
  i64 iFirst;

  pSeq = rowidSeqOpen(db, iDb);
  if( pSeq==0 ) return 0;
  for(i=0; i<pSeq->nRange; i++){
    if( pSeq->aRange[i].iRoot==iRoot ){
      pRange = &pSeq->aRange[i];
      if( iMin<pRange->iEnd ) return pRange;
      break;
    }
  }
  nBatch = pRange ? MIN(pRange->nBatch*2, ROWID_MXBATCH) : 1;
  if( iMin>LARGEST_INT64-2*ROWID_MXBATCH ) return 0;
  if( pRange==0 && replayGrow(db, (void**)&pSeq->aRange, &pSeq->nRangeAlloc,
                              pSeq->nRange+1, sizeof(RowidRange))
  ){
    return 0;
  }

  iChange = sqlite3PagerWalChange(sqlite3BtreePager(db->aDb[iDb].pBt));
  pSlot = rowidSlotAcquire(db, pSeq, iRoot);
  if( pSlot->nOpen==0
   && (pSlot->iRoot!=iRoot || (int)(pSlot->iChange - iChange)<=0)
  ){
    /* All transactions that used this slot are part of the current snapshot */
    pSlot->iRoot = iRoot;
    pSlot->iNext = 0;
    pSlot->iChange = iChange;
  }
  iFirst = MAX(iMin, pSlot->iNext);
  if( iFirst>LARGEST_INT64-2*ROWID_MXBATCH ){
    rowidSlotRelease(pSeq, pSlot);
    return 0;
  }
  pSlot->iNext = iFirst + nBatch;
  if( db->eConcurrent ){
    if( pRange==0 || pRange->bOpen==0 ) pSlot->nOpen++;
  }else if( (int)(iChange + 1 - pSlot->iChange)>0 ){
    /* This connection holds the write lock, so its commit will be next */
    pSlot->iChange = iChange + 1;
  }
  rowidSlotRelease(pSeq, pSlot);

  if( pRange==0 ){
    pRange = &pSeq->aRange[pSeq->nRange++];
    memset(pRange, 0, sizeof(RowidRange));
    pRange->iRoot = iRoot;
    pRange->iBase = iMin;
    pRange->iFirst = pRange->iUnused = iFirst;
  }else if( pRange->iEnd!=iFirst ){
    pRange->iFirst = pRange->iUnused = iFirst;
  }
  if( db->eConcurrent ) pRange->bOpen = 1;
  pRange->iEnd = iFirst + nBatch;
  pRange->nBatch = nBatch;
  return pRange;
}

/*
** Select a rowid for a new row in the table that cursor pC is open on. On
** entry, *piRowid is one more than the largest rowid in the table (or that has
** ever been in the table, for AUTOINCREMENT tables). If another connection is
** using that rowid then set *piRowid to a different value.
*/
int sqlite3ReplayNewRowid(sqlite3 *db, VdbeCursor *pC, i64 *piRowid){
  ReplayLog *p = db->pReplay;
  ReplayRun *pRun = (p && p->iCur>=0) ? &p->aRun[p->iCur] : 0;
  RowidRange *pRange;
  int iDb = pC->iDb;
  i64 iNew = *piRowid;

  if( iDb<0 || iDb==1 || pC->isEphemeral || pC->pgnoRoot<=1
   || (db->mDbFlags & DBFLAG_Vacuum)!=0
   || !sqlite3PagerIsWal(sqlite3BtreePager(db->aDb[iDb].pBt))
  ){
    return SQLITE_OK;
  }

  if( pRun && p->eState==REPLAY_ACTIVE && pRun->iId<pRun->nId ){
    ReplayRowid *pId = &pRun->aId[pRun->iId];
    i64 iOld = pId->iFirst + pRun->iIdOff;
    if( ++pRun->iIdOff>=pId->nRowid ){
      pRun->iId++;
      pRun->iIdOff = 0;
    }
    if( pId->iRoot==pC->pgnoRoot ){
      int res = 1;
      if( iOld<iNew ){
        int rc = sqlite3BtreeTableMoveto(pC->uc.pCursor, iOld, 0, &res);
        if( rc!=SQLITE_OK ) return rc;
      }
      if( res!=0 ){
        *piRowid = iOld;
        return SQLITE_OK;
      }
    }
  }

  pRange = rowidReserve(db, iDb, pC->pgnoRoot, iNew);
  if( pRange && iNew>=pRange->iBase ){
    /* If iNew is less than iBase then it belongs to a row that has been
    ** deleted by this transaction, and so it is not in use elsewhere. */
    iNew = MAX(iNew, pRange->iFirst);
    if( iNew>=pRange->iUnused ) pRange->iUnused = iNew+1;
    *piRowid = iNew;
  }

  if( pRun && p->eState==REPLAY_RECORD ){
    ReplayRowid *pId = pRun->nId ? &pRun->aId[pRun->nId-1] : 0;
    if( pId && pId->iRoot==pC->pgnoRoot && pId->iFirst+pId->nRowid==iNew ){
      pId->nRowid++;
    }else{
      if( pRun->nId>=pRun->nIdAlloc ){
        int nNew = pRun->nIdAlloc ? pRun->nIdAlloc*2 : 2;
        ReplayRowid *aNew;
        aNew = (ReplayRowid*)replayAlloc(db, (i64)nNew*sizeof(ReplayRowid));
        if( aNew==0 ) return SQLITE_NOMEM_BKPT;
        if( pRun->nId ) memcpy(aNew, pRun->aId, pRun->nId*sizeof(ReplayRowid));
        pRun->aId = aNew;
        pRun->nIdAlloc = nNew;
      }
      pId = &pRun->aId[pRun->nId++];
      pId->iRoot = pC->pgnoRoot;
      pId->nRowid = 1;
      pId->iFirst = iNew;
    }
  }
  return SQLITE_OK;
}

/**************************************************************************
** Queries that queue.
**
** Whether or not a statement is run by one transaction at a time depends on
** its class, which is found by looking up a hash of the SQL text in
** RowidShm.aClass[]. This starts out as unknown, and is updated at the end of
** each transaction. The fields of an entry are:
**
**   score    0 if unknown. Otherwise the statement queues if this is
**            CLASS_QUEUE or greater. It is CLASS_READER if no transaction is
**            known to have written to a b-tree after reading it using this
**            statement. It increases when a transaction that had to wait reads
**            something other than what the previous one did, and decreases if
**            waiting turns out to have been pointless.
**
**   serial   If not zero, then transactions beginning with this statement are
**            run one at a time. This is approximately the number of them still
**            to come divided by CLASS_NSERIAL.
**
**   lock     True if that was not enough to prevent a conflict, as there are
**            others that write to the same rows. In this case obtain the write
**            lock as well, as if by BEGIN IMMEDIATE.
**
**   fail     Determines the value that "serial" is set to by a conflict. This
**            grows if there is another soon after it has reached zero.
**
**   tag      Bits of the hash, to detect most collisions.
**
** Each entry of RowidShm.aQueue[] belongs to those combinations of a statement
** and parameter values that hash to it. The fields are:
**
**   process  RowidSeq.iProcess of the holder, or 0
**   thread   ReplayLog.iThread of the holder
**   waiting  True if the next holder should be one of those already waiting
**   value    Hash of the first row returned the last time it was held. Or, for
**            those entries that do not belong to a statement, a counter
**
** All of this only serves to avoid conflicts. Correctness never depends on it.
** So it does not matter if an entry is taken from a holder that died or that
** is taking too long.
*/
#define CLASS_READER     1
#define CLASS_QUEUE    128
#define CLASS_NEW      160
#define CLASS_STEP       8
#define CLASS_MXSCORE  255
#define CLASS_MXFAIL    10
#define CLASS_NSERIAL   32

#define QUEUE_SHORT      0        /* Entry for short transactions */
#define QUEUE_SERIAL     1        /* Entry for those to be run one at a time */
#define QUEUE_FIRST      2        /* First entry for use by statements */
#define QUEUE_HOLDER(x)  ((x) & ~(u64)0xffff)
#define QUEUE_WAITING    0x8000
#define QUEUE_VALUE(x)   ((x) & 0x7fff)

/* If others are waiting, a process may still run one transaction after another
** for this many microseconds. For short transactions this avoids most of the
** cost of switching between processes. */
#define QUEUE_USTURN  1000

/* Longest time to sleep in one go (in us). The longer a process has been waiting
** the longer it sleeps, as then there are likely to be many others. The first is
** for entries that do not belong to a statement, and are only held briefly. */
#define QUEUE_USSLEEP1 2000
#define QUEUE_USSLEEP2  250

/* Longest time to wait (in ms) while there might be others waiting for us */
#define QUEUE_MXNESTED  50

/* Likewise, if it is not known whether waiting serves any purpose */
#define QUEUE_MXUNKNOWN 250

/* Do not run a transaction again to obtain a newer snapshot if it has used
** more than this many virtual machine instructions. */
#define QUEUE_MXREFRESH 100000

/*
** Return the time in microseconds since some point in the past.
*/
static i64 queueTime(void){
#if REPLAY_QUEUE
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (i64)t.tv_sec*1000000 + t.tv_nsec/1000;
#else
  return 0;
#endif
}

typedef struct StmtClass StmtClass;
struct StmtClass {
  u32 score;
  u32 serial;
  u32 lock;
  u32 fail;
};

#if REPLAY_QUEUE
static void classGet(RowidSeq *pSeq, u32 iSql, StmtClass *p){
  u32 x = __atomic_load_n(&pSeq->pShm->aClass[iSql%1024], __ATOMIC_RELAXED);
  if( (x>>24)!=(iSql>>24) ) x = 0;
  p->score = x & 0xff;
  p->serial = (x>>8) & 0x7ff;
  p->lock = (x>>19) & 1;
  p->fail = (x>>20) & 0xf;
}
static void classPut(RowidSeq *pSeq, u32 iSql, const StmtClass *p){
  u32 x = p->score | (p->serial<<8) | (p->lock<<19) | (p->fail<<20)
        | (iSql & 0xff000000);
  __atomic_store_n(&pSeq->pShm->aClass[iSql%1024], x, __ATOMIC_RELAXED);
}

/*
** Mix x into hash h. Unlike the digest this has to be the same for all
** processes, and does not need to be of high quality.
*/
static u64 queueHash(u64 h, u64 x){
  h = (h ^ x) * (((u64)0x9E3779B9)<<32 | 0x7F4A7C15);
  return h ^ (h>>32);
}
static u64 queueHashBytes(u64 h, const char *z, int n){
  u64 x;
  for(; n>=8; n-=8, z+=8){
    memcpy(&x, z, 8);
    h = queueHash(h, x);
  }
  x = 0;
  memcpy(&x, z, n);
  return queueHash(h, x ^ ((u64)n<<56));
}

/*
** Return the bit that represents a b-tree in Vdbe.mReplayRead.
*/
static u64 queueBtreeMask(int iDb, int iRoot){
  return ((u64)1) << (queueHash(iDb, iRoot) & 63);
}

/*
** Set mReplayRead, mReplayWrite and iReplaySql of statement v.
*/
static void queueInitStmt(Vdbe *v){
  const Op *aOp = v->aOp;
  int nOp = v->nOp;
  SubProgram *pSub = v->pProgram;
  int bUpdate = 0;
  if( v->explain==0 ){
    while( 1 ){
      int i;
      for(i=0; i<nOp; i++){
        const Op *pOp = &aOp[i];
        switch( pOp->opcode ){
          case OP_OpenRead:
          case OP_ReopenIdx:
            v->mReplayRead |= queueBtreeMask(pOp->p3, pOp->p2);
            break;
          case OP_OpenWrite:
            v->mReplayWrite |= queueBtreeMask(pOp->p3, pOp->p2);
            break;
          case OP_Clear:
            v->mReplayWrite |= queueBtreeMask(pOp->p2, pOp->p1);
            break;
          case OP_Delete:
            bUpdate = 1;
            break;
          case OP_Insert:
            if( pOp->p5 & OPFLAG_ISUPDATE ) bUpdate = 1;
            break;
        }
      }
      if( pSub==0 ) break;
      aOp = pSub->aOp;
      nOp = pSub->nOp;
      pSub = pSub->pNext;
    }
  }
  if( bUpdate ) v->mReplayRead |= v->mReplayWrite;
  v->iReplaySql = (u32)queueHashBytes(0, v->zSql, sqlite3Strlen30(v->zSql));
  if( v->iReplaySql==0 ) v->iReplaySql = 1;
}

/*
** Return the index of the queue for statement v with its current parameters.
** The last entry of each 4096 bytes is not used. If two processes map the
** memory at the same time then the VFS might set the final byte to zero after
** it has already been put to use.
*/
static u16 queueIndex(Vdbe *v){
  u64 h = queueHash(0, v->iReplaySql);
  int i;
  for(i=0; i<v->nVar; i++){
    const Mem *pVar = &v->aVar[i];
    if( pVar->flags & (MEM_Str|MEM_Blob) ){
      h = queueHashBytes(h, pVar->z, pVar->n);
    }else if( pVar->flags & (MEM_Int|MEM_IntReal|MEM_Real) ){
      h = queueHash(h, (u64)pVar->u.i);
    }
    h = queueHash(h, pVar->flags & MEM_Null);
  }
  i = (int)(h % ArraySize(((RowidShm*)0)->aQueue));
  if( i<QUEUE_FIRST ) return i+QUEUE_FIRST;
  return (i & 511)==511 ? i-1 : i;
}

/*
** Value x, part of RowidShm.aQueue[], is held. Return true if the holder is
** known to have died.
*/
static int queueIsAbandoned(RowidSeq *pSeq, u64 x){
  u32 iProcess = (u32)(x>>32);
  if( (iProcess ^ pSeq->iProcess) & 0xffc00000 ) return 0;
  if( iProcess==0 ) return 0;
  return kill((pid_t)(iProcess & 0x3fffff), 0)!=0 && errno==ESRCH;
}

/*
** Wait for up to msWait milliseconds for entry iQueue. Return 0 if it could not
** be obtained. Otherwise 1, or 2 if there was a wait. If there is no sign of
** progress for msStall milliseconds then take the entry from the current holder.
*/
static int queueAcquire(sqlite3 *db, RowidSeq *pSeq, u16 iQueue, int msWait,
                        int msStall){
  u64 *pEntry = &pSeq->pShm->aQueue[iQueue];
  u64 iSelf = ((u64)pSeq->iProcess)<<32 | (u64)db->pReplay->iThread<<16;
  u64 iPrev = 0;
  i64 iStart = 0;                 /* Time of first attempt */
  i64 iTurn = 0;                  /* Time at which holder last changed */
  i64 iProgress = 0;              /* Time at which *pEntry last changed */
  i64 mxSleep = iQueue<QUEUE_FIRST ? QUEUE_USSLEEP1 : QUEUE_USSLEEP2;
  int nTry = 0;
  int bTake = 0;
  while( 1 ){
    i64 iNow, usSleep;
    u64 x = __atomic_load_n(pEntry, __ATOMIC_RELAXED);
    if( bTake && (x & ~(u64)QUEUE_WAITING)!=iPrev ) bTake = 0;
    if( bTake || (QUEUE_HOLDER(x)==0 && (nTry>1 || !(x & QUEUE_WAITING))) ){
      u64 iValue = QUEUE_VALUE(iQueue<QUEUE_FIRST ? x+1 : x);
      if( __atomic_compare_exchange_n(pEntry, &x, iSelf | iValue, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)
      ){
        return nTry>0 ? 2 : 1;
      }
      bTake = 0;
      continue;
    }
    if( QUEUE_HOLDER(x)==iSelf || msWait<=0 ) return 0;
    iNow = queueTime();
    x &= ~(u64)QUEUE_WAITING;
    if( nTry==0 ) iStart = iNow;
    if( nTry==0 || x!=iPrev ) iProgress = iNow;
    if( nTry==0 || QUEUE_HOLDER(x)!=QUEUE_HOLDER(iPrev) ) iTurn = iNow;
    iPrev = x;
    if( iNow-iProgress>=msStall*(i64)1000 ){
      bTake = 1;
      continue;
    }else if( iNow-iStart>=msWait*(i64)1000 ){
      return 0;
    }else if( (nTry & 15)==0 && queueIsAbandoned(pSeq, x) ){
      bTake = 1;
      continue;
    }else if( iNow-iTurn>=QUEUE_USTURN ){
      __atomic_compare_exchange_n(pEntry, &x, x | QUEUE_WAITING, 0,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    usSleep = MIN((iNow-iStart)/8, mxSleep);
    sqlite3OsSleep(db->pVfs, (int)MAX(usSleep, 50));
    nTry++;
  }
}

/*
** Release an entry, unless it has been taken by another transaction.
*/
static void queueRelease(ReplayLog *p, RowidSeq *pSeq, u16 iQueue){
  u64 *pEntry = &pSeq->pShm->aQueue[iQueue];
  u64 iSelf = ((u64)pSeq->iProcess)<<32 | (u64)p->iThread<<16;
  u64 x = __atomic_load_n(pEntry, __ATOMIC_RELAXED);
  while( QUEUE_HOLDER(x)==iSelf
      && !__atomic_compare_exchange_n(pEntry, &x, x & 0xffff, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)
  ){}
}

/*
** Obtain the write lock before running statement v, which is the first of the
** transaction. If this is not possible then carry on without.
**
** This is not done if this process has another connection to the same database.
** The application might want to use it before finishing the transaction.
*/
static int queueForWriteLock(sqlite3 *db, Vdbe *v){
  int msBusy = db->busyTimeout;
  int nOpen = 0;
  int rc;
  rc = sqlite3OsFileControl(sqlite3PagerFile(sqlite3BtreePager(db->aDb[0].pBt)),
                            SQLITE_FCNTL_OPEN_COUNT, &nOpen);
  if( rc!=SQLITE_OK || nOpen!=1 ) return SQLITE_OK;
  db->busyTimeout = MIN(msBusy, QUEUE_USLOCK/1000);
  rc = replayEscalate(db, v, 0);
  db->busyTimeout = msBusy;
  return (rc & 0xff)==SQLITE_BUSY ? SQLITE_OK : rc;
}
#endif /* REPLAY_QUEUE */

/*
** The application has finished with the transaction, and it is about to be
** committed. If there was contention recently then wait for others that are
** doing the same. This takes fewer system calls than trying to obtain the write
** lock time and again.
*/
static void replayQueueCommit(sqlite3 *db){
#if REPLAY_QUEUE
  ReplayLog *p = db->pReplay;
  i64 us = queueTime() - p->iStart;
  p->nShort = us<QUEUE_USSHORT ? p->nShort+1 : 0;
  if( p->nContend>0 ){
    p->nContend--;
    if( p->bShortHeld==0 && p->iFirstSql ){
      int eGot = queueAcquire(db, db->aDb[0].pRowidSeq, QUEUE_SHORT,
                              db->busyTimeout, QUEUE_MXTURN);
      p->bShortHeld = eGot>0;
      if( eGot==2 ) p->nContend = QUEUE_NCONTEND;
    }
  }
#endif
}

/*
** A transaction that is to be recorded has been opened.
*/
static void replayQueueBegin(ReplayLog *p){
  p->nRead = 0;
  p->nVmStep = 0;
  p->iFirstSql = 0;
  p->bShortHeld = 0;
  p->bSerialHeld = 0;
#if REPLAY_QUEUE
  p->iThread = (u32)queueHash(0, (u64)(uintptr_t)pthread_self()) & 0xffff;
#endif
}

/*
** The current transaction has finished. Release everything that is held, and
** update what is known about the statements that it used. Parameter bConflict
** is true if it was rolled back because of a conflict.
*/
static void replayQueueEnd(sqlite3 *db, int bCommit, int bConflict){
#if REPLAY_QUEUE
  ReplayLog *p = db->pReplay;
  RowidSeq *pSeq = db->aDb[0].pRowidSeq;
  StmtClass sClass;
  int i;
  for(i=0; i<p->nRead; i++){
    ReplayRead *pRead = &p->aRead[i];
    u32 score;
    classGet(pSeq, pRead->iSql, &sClass);
    score = sClass.score;
    if( bConflict ){
      if( pRead->bWritten ) score = CLASS_MXSCORE;
    }else if( bCommit ){
      if( score<=CLASS_READER ){
        score = pRead->bWritten ? CLASS_NEW : CLASS_READER;
      }else if( pRead->bWaited ){
        if( pRead->bWritten && !pRead->bSame ){
          score = MIN(score+CLASS_STEP, CLASS_MXSCORE);
        }else if( score>CLASS_READER+CLASS_STEP ){
          score -= CLASS_STEP;
        }
      }
    }
    if( score!=sClass.score ){
      sClass.score = score;
      classPut(pSeq, pRead->iSql, &sClass);
    }
    if( pRead->bHeld ) queueRelease(p, pSeq, pRead->iQueue);
  }
  p->nRead = 0;
  if( p->iFirstSql ){
    p->usLong = MAX(queueTime()-p->iStart, p->usLong - p->usLong/8);
  }
  if( p->iFirstSql && (bConflict || (p->iTx & 63)==0) ){
    classGet(pSeq, p->iFirstSql, &sClass);
    if( bConflict ){
      sClass.lock |= p->bSerialHeld;
      if( sClass.serial==0 ) sClass.fail = MIN(sClass.fail+2, CLASS_MXFAIL);
      sClass.serial = 1<<sClass.fail;
      classPut(pSeq, p->iFirstSql, &sClass);
    }else if( sClass.fail>0 && sClass.serial==0 ){
      sClass.fail--;
      if( sClass.fail==0 ) sClass.lock = 0;
      classPut(pSeq, p->iFirstSql, &sClass);
    }
  }
  p->iFirstSql = 0;
  if( p->bShortHeld ) queueRelease(p, pSeq, QUEUE_SHORT);
  if( p->bSerialHeld ) queueRelease(p, pSeq, QUEUE_SERIAL);
  p->bShortHeld = p->bSerialHeld = 0;
#endif
}

/*
** Statement v, which might modify the database, is being run.
*/
static void replayQueueWrite(ReplayLog *p, Vdbe *v){
#if REPLAY_QUEUE
  int i;
  if( v->iReplaySql==0 ) queueInitStmt(v);
  for(i=0; i<p->nRead; i++){
    if( p->aRead[i].mRead & v->mReplayWrite ) p->aRead[i].bWritten = 1;
  }
#endif
}

/*
** Statement v is about to be run, and will be recorded. If necessary, first
** wait for other transactions. If replayQueueResult() should be called with
** the result then set *ppRead.
**
** Any error is the result of running the transaction again. In this case
** *pzErr may be set. If the transaction holds the write lock when this function
** returns then it is no longer being recorded.
*/
static int replayQueue(
  sqlite3 *db,
  Vdbe *v,
  ReplayRead **ppRead,
  char **pzErr
){
  int rc = SQLITE_OK;
#if REPLAY_QUEUE
  ReplayLog *p = db->pReplay;
  Pager *pPager = sqlite3BtreePager(db->aDb[0].pBt);
  StmtClass sClass;
  ReplayRead *pRead;
  RowidSeq *pSeq;
  int bLock = 0;
  int eGot;

  if( db->nVdbeActive>0 || !sqlite3PagerIsWal(pPager) ) return SQLITE_OK;
  if( v->iReplaySql==0 ) queueInitStmt(v);
  if( p->nRun>0
   && (v->nResColumn==0 || v->mReplayRead==0 || p->nRead>=REPLAY_MXREAD)
  ){
    return SQLITE_OK;
  }
  pSeq = rowidSeqOpen(db, 0);
  if( pSeq==0 ) return SQLITE_OK;
  classGet(pSeq, v->iReplaySql, &sClass);

  if( p->nRun==0 ){
    p->iFirstSql = v->iReplaySql;
    if( sClass.serial>0 ){
      if( (p->iTx % CLASS_NSERIAL)==0 ){
        sClass.serial--;
        classPut(pSeq, v->iReplaySql, &sClass);
      }
      p->bSerialHeld = queueAcquire(db, pSeq, QUEUE_SERIAL,
                                    db->busyTimeout, db->busyTimeout)>0;
      bLock = sClass.lock && p->bSerialHeld && p->usLong<QUEUE_USLOCK;
    }else if( p->nContend>0 && p->nShort>=QUEUE_NSHORT ){
      eGot = queueAcquire(db, pSeq, QUEUE_SHORT, db->busyTimeout, QUEUE_MXTURN);
      p->bShortHeld = eGot>0;
      if( eGot==2 ) p->nContend = QUEUE_NCONTEND;
    }
    p->iStart = queueTime();
    if( v->nResColumn==0 || v->mReplayRead==0 ){
      return bLock ? queueForWriteLock(db, v) : SQLITE_OK;
    }
  }

  pRead = &p->aRead[p->nRead];
  memset(pRead, 0, sizeof(ReplayRead));
  pRead->iSql = v->iReplaySql;
  pRead->mRead = v->mReplayRead;
  pRead->bWritten = (v->mReplayRead & v->mReplayWrite)!=0;
  if( sClass.score==0 || sClass.score>=CLASS_QUEUE ){
    int msWait = db->busyTimeout;
    int msStall = msWait;
    int i;
    if( sClass.score==0 ) msWait = MIN(msWait, QUEUE_MXUNKNOWN);
    for(i=0; i<p->nRead; i++){
      if( p->aRead[i].bHeld ) msWait = MIN(msWait, QUEUE_MXNESTED);
    }
    pRead->iQueue = queueIndex(v);
    eGot = queueAcquire(db, pSeq, pRead->iQueue, msWait, msStall);
    if( eGot==0 && sClass.score==0 ){
      /* Perhaps it has become known in the meantime */
      classGet(pSeq, v->iReplaySql, &sClass);
      if( sClass.score>=CLASS_QUEUE && msWait==QUEUE_MXUNKNOWN ){
        eGot = queueAcquire(db, pSeq, pRead->iQueue, msStall, msStall);
      }
    }
    pRead->bHeld = eGot>0;
    pRead->bWaited = eGot>1;
    if( eGot ) *ppRead = pRead;
  }
  p->nRead++;
  if( bLock ) return queueForWriteLock(db, v);

  /* If there is already a snapshot, then what this statement returns might be
  ** out of date. Move to the latest one if what was read so far is not. */
  if( pRead->bHeld && p->nStep>0 && p->nVmStep<QUEUE_MXREFRESH
   && db->nDb==2 && !replayIsObserved(db)
   && sqlite3PagerSnapshotState(pPager)==SNAPSHOT_STALE
  ){
    rc = replayTransaction(db, REPLAY_REFRESH, pzErr);
  }
#endif
  return rc;
}

/*
** Statement v returned rc when it was first stepped, and pRead->bHeld is true.
*/
static void replayQueueResult(sqlite3 *db, Vdbe *v, int rc, ReplayRead *pRead){
#if REPLAY_QUEUE
  RowidSeq *pSeq = db->aDb[0].pRowidSeq;
  u64 *pEntry = &pSeq->pShm->aQueue[pRead->iQueue];
  u64 iSelf = ((u64)pSeq->iProcess)<<32 | (u64)db->pReplay->iThread<<16;
  u64 aHash[4] = {0, 0, 0, 0};
  u64 x, iValue;
  int i;
  replayHashInt(aHash, rc);
  if( rc==SQLITE_ROW ){
    for(i=0; i<v->nResColumn; i++) replayHashMem(aHash, &v->pResultRow[i]);
  }
  iValue = MAX((aHash[0]^aHash[1]^aHash[2]^aHash[3]) & 0x7fff, 1);
  x = __atomic_load_n(pEntry, __ATOMIC_RELAXED);
  if( QUEUE_HOLDER(x)==iSelf ){
    pRead->bSame = QUEUE_VALUE(x)==iValue;
    __atomic_compare_exchange_n(pEntry, &x, x-QUEUE_VALUE(x)+iValue, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
  }
#endif
}

#endif /* SQLITE_OMIT_CONCURRENT */
