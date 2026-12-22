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
** The Node.js executable contains a private copy of SQLite that cannot be
** exchanged using the dynamic linker. This file, which is part of
** libsqoolite.c, replaces it anyway:
**
**     LD_PRELOAD=/path/to/libsqoolite.so node app.js
**
** Before main() runs, each public SQLite function found in the symbol table
** of the executable has its first instruction overwritten by a jump to the
** function of the same name in this library. The program is not modified on
** disk. A program that uses a shared libsqlite3.so needs none of this, as
** LD_PRELOAD alone is enough.
**
** This does not work for programs built using link-time optimization, Bun for
** example, as the bodies of functions may have been inlined into their
** callers. Such programs are left alone.
**
** Either every function is replaced or none are. SQLITE_PRELOAD_VERBOSE=1
** in the environment causes the outcome to be written to standard error.
**
** Only Linux on x86-64 is supported. Elsewhere this file is empty.
*/
#if defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define PRELOAD_JUMP     5        /* Bytes of code overwritten: jmp rel32 */
#define PRELOAD_ISLAND   16       /* Bytes used by an absolute jump */
#define PRELOAD_MAXPATCH 1024     /* Maximum number of functions replaced */

typedef struct PreloadPatch PreloadPatch;
typedef struct Preload Preload;

struct PreloadPatch {
  u8 *pFrom;                      /* Function in the executable */
  void *pTo;                      /* Function in this library */
};

struct Preload {
  u8 *aText; size_t nText;        /* Largest executable segment */
  ElfW(Addr) iBase;               /* Load address of the executable */
  void *pSelf;                    /* dlopen() handle for this library */
  const char *zErr;               /* Reason for giving up */
  int nPatch;
  PreloadPatch aPatch[PRELOAD_MAXPATCH];
};

/* Compile-time defaults of the replaced library that change the meaning of
** SQL statements, and so are carried over. */
static struct {
  int bForeignKeys;
  int bDqsDml;
  int bDqsDdl;
} preloadDefault;

/*
** Used in place of sqlite3_busy_timeout(). Node.js calls that with a timeout of
** zero for each database it opens, unless the application has specified
** something else. That would undo SQLITE_DEFAULT_BUSY_TIMEOUT, so a timeout of
** zero is ignored if the handle has not been used yet.
*/
static int preloadBusyTimeout(sqlite3 *db, int ms){
  if( ms==0 && db->pVdbe==0 && !DbHasProperty(db, 0, DB_SchemaLoaded) ){
    return SQLITE_OK;
  }
  return sqlite3_busy_timeout(db, ms);
}

/*
** Called for each database handle opened by the program.
*/
static int preloadOpenHook(
  sqlite3 *db,
  char **pzErr,
  const sqlite3_api_routines *pApi
){
  sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY,
                    preloadDefault.bForeignKeys, (int*)0);
  sqlite3_db_config(db, SQLITE_DBCONFIG_DQS_DML,
                    preloadDefault.bDqsDml, (int*)0);
  sqlite3_db_config(db, SQLITE_DBCONFIG_DQS_DDL,
                    preloadDefault.bDqsDdl, (int*)0);
  return SQLITE_OK;
}

static int preloadPhdr(struct dl_phdr_info *pInfo, size_t sz, void *pCtx){
  Preload *p = (Preload*)pCtx;
  int i;
  p->iBase = pInfo->dlpi_addr;
  for(i=0; i<pInfo->dlpi_phnum; i++){
    const ElfW(Phdr) *pHdr = &pInfo->dlpi_phdr[i];
    if( pHdr->p_type==PT_LOAD && (pHdr->p_flags & PF_X)
     && pHdr->p_filesz>p->nText
    ){
      p->aText = (u8*)(p->iBase + pHdr->p_vaddr);
      p->nText = pHdr->p_filesz;
    }
  }
  return 1;                       /* The first entry is the executable */
}

static int preloadInText(Preload *p, const void *pAddr){
  return (u8*)pAddr>=p->aText && (u8*)pAddr<p->aText+p->nText-PRELOAD_JUMP;
}

static void preloadAdd(Preload *p, u8 *pFrom, void *pTo){
  int i;
  for(i=0; i<p->nPatch; i++){
    if( p->aPatch[i].pFrom==pFrom ){
      if( p->aPatch[i].pTo!=pTo ){
        p->zErr = "two functions share an implementation";
      }
      return;
    }
  }
  if( p->nPatch==PRELOAD_MAXPATCH ){
    p->zErr = "too many functions";
  }else{
    p->aPatch[p->nPatch].pFrom = pFrom;
    p->aPatch[p->nPatch].pTo = pTo;
    p->nPatch++;
  }
}

/*
** Return true if function pFunc, which is nByte bytes in size, or the padding
** that follows it, has space for a jump instruction.
*/
static int preloadHasSpace(const u8 *pFunc, u64 nByte){
  static const u8 aNop[] = {   /* Bytes that appear in multi-byte NOPs */
    0x00, 0x0f, 0x1f, 0x2e, 0x40, 0x44, 0x66, 0x80, 0x84, 0x90, 0xcc
  };
  for(; nByte<PRELOAD_JUMP; nByte++){
    if( ((u64)&pFunc[nByte] & 15)==0 ) return 0;
    if( memchr(aNop, pFunc[nByte], sizeof(aNop))==0 ) return 0;
  }
  return 1;
}

/*
** Find the functions to replace.
*/
static void preloadFind(Preload *p){
  struct stat sStat;
  u8 *a = MAP_FAILED;
  int fd = open("/proc/self/exe", O_RDONLY|O_CLOEXEC);
  if( fd<0 ) return;
  if( fstat(fd, &sStat)==0 && sStat.st_size>(i64)sizeof(ElfW(Ehdr)) ){
    a = mmap(0, sStat.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  }
  close(fd);
  if( a!=MAP_FAILED ){
    u64 n = sStat.st_size;
    const ElfW(Ehdr) *pEhdr = (const ElfW(Ehdr)*)a;
    const ElfW(Shdr) *aShdr = (const ElfW(Shdr)*)&a[pEhdr->e_shoff];
    int bSeparate = 0;            /* True if sqlite3.c is a separate object */
    int i;
    if( pEhdr->e_shoff==0
     || pEhdr->e_shoff+(u64)pEhdr->e_shnum*sizeof(ElfW(Shdr))>n
    ){
      munmap(a, n);
      return;
    }
    for(i=0; i<pEhdr->e_shnum && p->zErr==0; i++){
      const ElfW(Shdr) *pSym = &aShdr[i];
      const ElfW(Shdr) *pStr;
      const ElfW(Sym) *aSym;
      u64 j;
      if( pSym->sh_type!=SHT_SYMTAB && pSym->sh_type!=SHT_DYNSYM ) continue;
      if( pSym->sh_link>=pEhdr->e_shnum ) continue;
      pStr = &aShdr[pSym->sh_link];
      if( pSym->sh_offset+pSym->sh_size>n ) continue;
      if( pStr->sh_offset+pStr->sh_size>n ) continue;
      aSym = (const ElfW(Sym)*)&a[pSym->sh_offset];
      for(j=0; j<pSym->sh_size/sizeof(ElfW(Sym)); j++){
        const char *z;
        void *pTo;
        u8 *pFrom;
        int eType = ELF64_ST_TYPE(aSym[j].st_info);
        if( aSym[j].st_name>=pStr->sh_size ) continue;
        z = (const char*)&a[pStr->sh_offset + aSym[j].st_name];
        if( eType==STT_FILE && strcmp(z, "sqlite3.c")==0 ) bSeparate = 1;
        if( eType!=STT_FUNC || aSym[j].st_shndx==SHN_UNDEF ) continue;
        if( strncmp(z, "sqlite3", 7)!=0 ) continue;
        if( z[7]!='_' && strncmp(&z[7], "session", 7)!=0
         && strncmp(&z[7], "change", 6)!=0 && strncmp(&z[7], "rebaser", 7)!=0
        ){
          continue;               /* Not part of the public interface */
        }
        pTo = dlsym(p->pSelf, z);
        if( pTo==(void*)sqlite3_busy_timeout ) pTo = (void*)preloadBusyTimeout;
        if( pTo==0 ) continue;
        pFrom = (u8*)(p->iBase + aSym[j].st_value);
        if( !preloadInText(p, pFrom)
         || !preloadHasSpace(pFrom, aSym[j].st_size)
        ){
          p->zErr = "a function is too small";
          break;
        }
        preloadAdd(p, pFrom, pTo);
      }
    }
    if( p->nPatch>0 && bSeparate==0 && p->zErr==0 ){
      p->zErr = "the program uses link-time optimization";
    }
    munmap(a, n);
  }
}

/*
** Allocate nByte bytes of memory that all of the text segment can reach using
** a 32-bit displacement.
*/
static u8 *preloadIslands(Preload *p, size_t nByte){
  const u64 iMax = 0x7fff0000;
  const u64 iStep = 1<<20;
  u64 iText = (u64)p->aText;
  u64 iEnd = iText + p->nText;
  u64 i;
  for(i=iStep; i<iMax; i+=iStep){
    int j;
    for(j=0; j<2; j++){
      u64 iTry = j ? (iEnd+i) : (iText-i);
      u8 *a;
      iTry &= ~(u64)0xffff;
      if( j==0 && (iText<i+0x10000 || iEnd-iTry>=iMax) ) continue;
      if( j==1 && iTry+nByte-iText>=iMax ) continue;
      a = mmap((void*)iTry, nByte, PROT_READ|PROT_WRITE,
               MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE, -1, 0);
      if( a==(u8*)iTry ) return a;
      if( a!=MAP_FAILED ) munmap(a, nByte);
    }
  }
  return 0;
}

/*
** Overwrite the functions.
*/
static void preloadApply(Preload *p){
  const u64 szPage = (u64)sysconf(_SC_PAGESIZE);
  size_t nIsland = ROUND8(p->nPatch*PRELOAD_ISLAND + szPage) & ~(szPage-1);
  u8 *aIsland = preloadIslands(p, nIsland);
  u8 *pMin = p->aPatch[0].pFrom;
  u8 *pMax = pMin;
  u8 *aNew;
  size_t nCopy;
  int i;

  if( aIsland==0 ){
    p->zErr = "no address space near the executable";
    return;
  }
  for(i=0; i<p->nPatch; i++){
    u8 *a = &aIsland[i*PRELOAD_ISLAND];
    a[0] = 0xff; a[1] = 0x25;     /* jmp [rip+0] */
    memset(&a[2], 0, 4);
    memcpy(&a[6], &p->aPatch[i].pTo, 8);
    pMin = MIN(pMin, p->aPatch[i].pFrom);
    pMax = MAX(pMax, p->aPatch[i].pFrom+PRELOAD_JUMP);
  }

  /* Patch a copy of the code and then move it over the original in one step.
  ** Unlike making the original writable, this is allowed by SELinux policies
  ** that forbid executing a modified file mapping, and leaves the original
  ** untouched should anything fail. */
  pMin = (u8*)((u64)pMin & ~(szPage-1));
  nCopy = ((size_t)(pMax-pMin) + szPage-1) & ~(szPage-1);
  aNew = mmap(0, nCopy, PROT_READ|PROT_WRITE,
              MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  if( aNew==MAP_FAILED ){
    munmap(aIsland, nIsland);
    p->zErr = "out of memory";
    return;
  }
  memcpy(aNew, pMin, MIN(nCopy, (size_t)(p->aText+p->nText-pMin)));
  for(i=0; i<p->nPatch; i++){
    u8 *pFrom = p->aPatch[i].pFrom;
    u8 *a = &aNew[pFrom-pMin];
    int iRel = (int)(&aIsland[i*PRELOAD_ISLAND] - (pFrom+PRELOAD_JUMP));
    a[0] = 0xe9;                  /* jmp rel32 */
    memcpy(&a[1], &iRel, 4);
  }
  if( mprotect(aIsland, nIsland, PROT_READ|PROT_EXEC)
   || mprotect(aNew, nCopy, PROT_READ|PROT_EXEC)
   || mremap(aNew, nCopy, nCopy, MREMAP_MAYMOVE|MREMAP_FIXED, pMin)!=pMin
  ){
    munmap(aNew, nCopy);
    munmap(aIsland, nIsland);
    p->zErr = "the system does not allow code to be modified";
  }
}

__attribute__((constructor)) static void preloadMain(void){
  static Preload sPreload;
  Preload *p = &sPreload;
  Dl_info sInfo;
  int i;
  int (*xOption)(const char*) = 0;

  dl_iterate_phdr(preloadPhdr, p);
  if( p->aText==0 || preloadInText(p, (void*)sqlite3_open_v2) ) return;
  if( dladdr((void*)sqlite3_open_v2, &sInfo)==0 ) return;
  p->pSelf = dlopen(sInfo.dli_fname, RTLD_LAZY|RTLD_NOLOAD);
  if( p->pSelf==0 ) return;

  preloadFind(p);
  for(i=0; i<p->nPatch; i++){
    if( p->aPatch[i].pTo==(void*)sqlite3_compileoption_used ){
      xOption = (int(*)(const char*))p->aPatch[i].pFrom;
    }
  }
  if( p->nPatch>0 && p->zErr==0 && xOption==0 ){
    p->zErr = "sqlite3_compileoption_used() is missing";
  }
  if( p->nPatch>0 && p->zErr==0 ){
    int bNoDqs = xOption("DQS=0");
    preloadDefault.bForeignKeys = xOption("DEFAULT_FOREIGN_KEYS=1");
    preloadDefault.bDqsDml = !bNoDqs && !xOption("DQS=2");
    preloadDefault.bDqsDdl = !bNoDqs && !xOption("DQS=1");
    preloadApply(p);
    if( p->zErr==0 ){
      sqlite3_auto_extension((void(*)(void))preloadOpenHook);
    }
  }
  if( getenv("SQLITE_PRELOAD_VERBOSE") ){
    if( p->zErr ){
      fprintf(stderr, "sqoolite: SQLite was not replaced: %s\n", p->zErr);
    }else if( p->nPatch ){
      fprintf(stderr, "sqoolite: replaced %d functions\n", p->nPatch);
    }
  }
}
#endif /* defined(__linux__) && defined(__x86_64__) */
