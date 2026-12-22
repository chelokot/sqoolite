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
** Calling from a language runtime into C once for each value is slow. The
** functions in this file bind all of the parameters of a statement, or read
** many rows, using a single call and a buffer supplied by the caller.
**
** The buffer begins with an array of RowCell objects. The content of strings
** and blobs is stored elsewhere in the buffer.
*/
typedef struct RowCell RowCell;
struct RowCell {
  u32 eType;                      /* SQLITE_INTEGER etc., or a ROWCELL_* value */
  u32 nByte;                      /* Size of string or blob */
  union {
    double r;                     /* SQLITE_FLOAT */
    i64 i;                        /* SQLITE_INTEGER */
    double iOff;                  /* Offset of string or blob in buffer */
  } u;
};

#define ROWCELL_UNBOUND  0        /* Parameter to be left unbound */
#define ROWCELL_ASCII    6        /* SQLITE_TEXT that contains ASCII only */

#define ROWCELL_TEXT16   7        /* SQLITE_TEXT encoded as UTF-16 */

/*
** The arguments and results of sqoolite_fetch().
*/
typedef struct RowFetch RowFetch;
struct RowFetch {
  u8 *aBuf;                       /* IN: Buffer to write rows to */
  int nBuf;                       /* IN: Size of aBuf[] in bytes */
  int nMax;                       /* IN: Maximum number of rows to read */
  int bPending;                   /* IN: The current row has not been read */
  int bDouble;                    /* IN: Convert integers to floating point */
  int rc;                         /* OUT: Result of the last sqlite3_step() */
  int nRow;                       /* OUT: Number of rows written */
  int nCol;                       /* OUT: Number of columns in each row */
  int nReq;                       /* OUT: If a row did not fit, its size */
  int iSchema;                    /* OUT: Changes when the columns might have */
};

static int rowsIsAscii(const u8 *z, int n){
  u64 x = 0;
  for(; n>=8; n-=8, z+=8){
    u64 y;
    memcpy(&y, z, 8);
    x |= y;
  }
  for(; n>0; n--, z++) x |= *z;
  return (x & 0x8080808080808080ULL)==0;
}

/*
** Read rows from pStmt. Unless p->bPending is true, in which case the last
** call was unable to fit the current row, begin by calling sqlite3_step().
*/
SQLITE_API void sqoolite_fetch(sqlite3_stmt *pStmt, RowFetch *p){
  u8 *aBuf = p->aBuf;
  RowCell *pCell = (RowCell*)aBuf;
  i64 iEnd = p->nBuf;
  int rc = p->bPending ? SQLITE_ROW : sqlite3_step(pStmt);
  int nCol = sqlite3_column_count(pStmt);
  int nRow = 0;

  p->nReq = 0;
  while( rc==SQLITE_ROW && nRow<p->nMax ){
    RowCell *aCell = pCell;
    i64 iStart = ((u8*)&aCell[nCol] - aBuf);
    i64 iNext = iEnd;
    int i;
    for(i=0; i<nCol; i++){
      int n;
      const void *z;
      int eType = sqlite3_column_type(pStmt, i);
      RowCell cell;
      cell.eType = (u32)eType;
      cell.nByte = 0;
      cell.u.i = 0;
      switch( eType ){
        case SQLITE_INTEGER:
          cell.u.i = sqlite3_column_int64(pStmt, i);
          if( p->bDouble ) cell.u.r = (double)cell.u.i;
          break;
        case SQLITE_FLOAT:
          cell.u.r = sqlite3_column_double(pStmt, i);
          break;
        case SQLITE_TEXT:
        case SQLITE_BLOB:
          if( eType==SQLITE_TEXT ){
            z = sqlite3_column_text(pStmt, i);
          }else{
            z = sqlite3_column_blob(pStmt, i);
          }
          n = z ? sqlite3_column_bytes(pStmt, i) : 0;
          iNext -= n;
          if( iNext>=iStart ){
            if( n>0 ) memcpy(&aBuf[iNext], z, n);
            if( eType==SQLITE_TEXT && rowsIsAscii((const u8*)z, n) ){
              cell.eType = ROWCELL_ASCII;
            }
          }
          cell.nByte = (u32)n;
          cell.u.iOff = (double)iNext;
          break;
      }
      if( iNext>=iStart ) aCell[i] = cell;
    }
    if( iNext<iStart ){
      i64 nReq = iStart - ((u8*)aCell - aBuf) + (iEnd - iNext);
      p->nReq = (int)MIN(nReq, 0x7fffffff);
      break;
    }
    iEnd = iNext;
    pCell = &aCell[nCol];
    nRow++;
    if( nRow<p->nMax ) rc = sqlite3_step(pStmt);
  }
  p->rc = rc;
  p->nRow = nRow;
  p->nCol = nCol;
  p->iSchema = sqlite3_stmt_status(pStmt, SQLITE_STMTSTATUS_REPREPARE, 0);
}

/*
** Bind the nCell values in buffer aBuf to the parameters of pStmt.
*/
SQLITE_API int sqoolite_bind(sqlite3_stmt *pStmt, const u8 *aBuf, int nCell){
  const RowCell *aCell = (const RowCell*)aBuf;
  int rc = sqlite3_clear_bindings(pStmt);
  int i;
  for(i=0; i<nCell && rc==SQLITE_OK; i++){
    const RowCell *p = &aCell[i];
    switch( p->eType ){
      case SQLITE_INTEGER:
        rc = sqlite3_bind_int64(pStmt, i+1, p->u.i);
        break;
      case SQLITE_FLOAT:
        rc = sqlite3_bind_double(pStmt, i+1, p->u.r);
        break;
      case SQLITE_TEXT:
        rc = sqlite3_bind_text64(pStmt, i+1, (const char*)&aBuf[(i64)p->u.iOff],
                                 p->nByte, SQLITE_TRANSIENT, SQLITE_UTF8);
        break;
      case ROWCELL_TEXT16:
        rc = sqlite3_bind_text64(pStmt, i+1, (const char*)&aBuf[(i64)p->u.iOff],
                                 p->nByte, SQLITE_TRANSIENT, SQLITE_UTF16LE);
        break;
      case SQLITE_BLOB:
        rc = sqlite3_bind_blob64(pStmt, i+1, &aBuf[(i64)p->u.iOff], p->nByte,
                                 SQLITE_TRANSIENT);
        break;
    }
  }
  return rc;
}

/*
** Run pStmt to completion. Set aOut[0] to the number of changes made, and
** aOut[1] to the last insert rowid.
*/
SQLITE_API int sqoolite_run(sqlite3_stmt *pStmt, i64 *aOut){
  sqlite3 *db = sqlite3_db_handle(pStmt);
  int nChange = sqlite3_total_changes(db);
  int rc;
  do{
    rc = sqlite3_step(pStmt);
  }while( rc==SQLITE_ROW );
  aOut[0] = sqlite3_total_changes(db) - nChange;
  aOut[1] = sqlite3_last_insert_rowid(db);
  return rc;
}
