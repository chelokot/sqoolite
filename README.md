<h1 align="center">sqoolite</h1>

SQLite without `database is locked`. A fork of the
[`begin-concurrent`](https://github.com/sqlite/sqlite/tree/begin-concurrent)
branch: same C API, same SQL, same file format, so existing drivers and ORMs
work without changes to the application.

An ordinary `BEGIN` takes no lock. If another connection commits first and the
transactions collide, sqoolite runs the statements of the later one again on top
of the new data and compares everything the application has seen: rows, error
codes, change counts, generated ids. If nothing differs, the commit succeeds and
the application never learns about the collision. If something differs, `COMMIT`
fails with `SQLITE_BUSY_SNAPSHOT` and names the statement whose result changed.
Every committed history is serializable.

Transactions that would really conflict wait for each other instead. sqoolite
notices statements that read what the same transaction later overwrites, and lets
one transaction at a time run such a statement with the same parameters. So "read
row 7, compute, write row 7" forms a queue for row 7, as does "take the oldest
job", while everyone working on other rows continues in parallel. No lock is held
in the database file meanwhile: a process that is stuck or killed delays only
those that want the same row, for no longer than `busy_timeout`.

## Numbers

Each process reads a row, works for a while and writes the row back. "SQLite" is
version 3.55.0 set up the way it is usually recommended: WAL, `BEGIN IMMEDIATE`
and a 5 s timeout. sqoolite runs a plain `BEGIN` without any settings.

| Processes | Work | | SQLite tx/s | p99 | failed | sqoolite tx/s | p99 | failed |
|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 16 | 5 ms | own row each | 198 | 3138 ms | 0 | **3028** | **8 ms** | 0 |
| 64 | 5 ms | own row each | 205 | 5007 ms | 7.2% | **9234** | **49 ms** | **0** |
| 200 | 10 ms | own row each | 126 | 5017 ms | 22% | **8432** | **195 ms** | **0** |
| 16 | 5 ms | own row each, and one more process that never commits | 0 | | 100% | **3006** | **7 ms** | **0** |
| 16 | 5 ms | all the same row | 198 | 3137 ms | 0 | 200 | **359 ms** | 0 |
| 16 | 5 ms | all take the oldest job | 197 | 3138 ms | 0 | 200 | **346 ms** | 0 |
| 16 | 5 ms | two random rows of 1000 | 196 | 3138 ms | **0** | **394** | **409 ms** | 0.25% |
| 16 | none | own row each | **51958** | 0.04 ms | 0 | 29898 | 11 ms | 0 |
| 16 | none | all the same row | 28576 | 0.13 ms | 0 | 35447 | 8 ms | 0 |

Median of three interleaved runs of [test/replaybench.c](test/replaybench.c) on a
laptop that was also running other jobs. The last two rows vary by a factor of two
between runs. There SQLite lets one process run for a long time while the others
starve: its longest wait was 1.3 s, that of sqoolite 0.12 s.

With a single process that does no work between statements, a transaction takes
between 9% less and 1% more time than `BEGIN IMMEDIATE` in SQLite.

## Use it

Nothing has to be compiled. Everything below is part of each
[release](https://github.com/chelokot/sqoolite/releases), for Linux (glibc 2.28 or
later, and musl) on x86-64 and arm64, and for macOS.

**Bun**, `bun:sqlite`, no change to the application:

```sh
bun add https://github.com/chelokot/sqoolite/releases/download/v2.0.0/sqoolite.tgz
echo 'preload = ["sqoolite/bun"]' >> bunfig.toml
```

The line has to come before any `[section]` of `bunfig.toml`.
On Macs with Apple Silicon this has no effect other than a warning, because Bun
crashes there when it calls the library. Bun continues to use its own SQLite.

**Node.js**, `node:sqlite`, Linux x86-64 only, no change to the application:

```sh
npm install https://github.com/chelokot/sqoolite/releases/download/v2.0.0/sqoolite.tgz
LD_PRELOAD=$(npx sqoolite) node app.js
```

The SQLite inside the executable is redirected to the library when the process
starts.

**Deno**, `@db/sqlite`, for example in a `Dockerfile`:

```dockerfile
ADD --chmod=644 https://github.com/chelokot/sqoolite/releases/download/v2.0.0/libsqoolite-deno-linux-amd64.so /usr/local/lib/libsqoolite.so
ENV DENO_SQLITE_PATH=/usr/local/lib/libsqoolite.so
```

**Python and anything else linked to the system's SQLite**, on Linux: load
`libsqoolite-linux-amd64.so` with `LD_PRELOAD`.

**Drivers that contain SQLite** have to be compiled, using
`sqoolite-amalgamation.zip`:

* better-sqlite3: `--sqlite3=<directory>`, as described in its
  [guide](https://github.com/WiseLibs/better-sqlite3/blob/master/docs/compilation.md);
* Rust, rusqlite: build a static `libsqlite3.a` and set `SQLITE3_STATIC=1`,
  `SQLITE3_LIB_DIR` and `SQLITE3_INCLUDE_DIR`. Do not enable `bundled`.

These drivers change some compile-time options, and a custom build loses them. Most
important, better-sqlite3 turns foreign keys on: without
`SQLITE_DEFAULT_FOREIGN_KEYS=1` they are silently not enforced. Compare
`PRAGMA compile_options` before and after.

Whatever you use, `PRAGMA replay` returns 1 if it is sqoolite that answers, and
nothing otherwise.

A database that already exists keeps its journal mode. Run
`PRAGMA journal_mode=WAL` on it once, otherwise writers still take the lock.

`PRAGMA replay_stats` returns the number of replayed transactions, of
transactions that had to take the write lock early, and of real conflicts.

## Different defaults

| | SQLite | sqoolite | Compile-time option |
|---|---|---|---|
| Journal of new databases | `DELETE` | `WAL` | `SQLITE_DEFAULT_WAL` |
| `busy_timeout` | 0 | 5000 ms | `SQLITE_DEFAULT_BUSY_TIMEOUT` |
| `synchronous` in WAL mode | `FULL` | `NORMAL` | `SQLITE_DEFAULT_WAL_SYNCHRONOUS` |
| `PRAGMA replay` | | on | `SQLITE_DEFAULT_REPLAY` |
| Longest sleep while waiting for a lock | 100 ms | 1 ms | `SQLITE_BUSY_MXDELAY` |

`synchronous=NORMAL` cannot corrupt a database, but the last transactions may be
lost if the machine loses power.

## Know the limits

* `COMMIT` can still fail, so be prepared to roll back and retry. Transactions
  queue once it is known that they need to, and that takes a few conflicts to find
  out if two of them wait for each other's rows, or if a row they depend on is
  also changed by statements that do not read it first. Transactions of that kind
  are then run one at a time for a while. An application that cannot retry should
  use `BEGIN IMMEDIATE`, which works the way it does in SQLite.
* A thread that has two transactions open on the same row does not wait for
  itself. The second to commit gets a conflict.
* Queues need Linux, macOS or another Unix.
* SQL functions defined by the application may be called again during a replay.
* Autoincrement ids are unique, but may have gaps and commit out of order, like
  sequences in Postgres. They are handed out using shared memory in a small
  `<database>-ids-shm` file next to an empty `<database>-ids`. Both are deleted
  when the last connection closes.
* All processes that write to one database should use sqoolite. The file stays a
  normal SQLite database, but another library does not see the `-ids` file and
  may pick an id that is already taken. The later transaction then gets another
  id, or a conflict if the application has already read the first one.
* Transactions that change the schema, exceed 32 MB of changes, or run on a
  database in rollback-journal or auto-vacuum mode take the write lock. Replay is
  also off for connections with commit, rollback or update hooks and shared cache.
* WAL needs all connections on the same machine: no network file systems.

## Fixed on top of upstream

`BEGIN CONCURRENT` in the upstream branch could corrupt a database or crash:

* after `ROLLBACK TO`, stale pages could overwrite pages committed by others;
* after `ROLLBACK TO` or `RELEASE`, free pages could be mistaken for used ones;
* every commit with 64 KB pages failed with `SQLITE_CORRUPT`;
* an I/O error while pages are moved by `COMMIT` led to a crash or endless loop.

## Tests

`replay.test`, `replayrand.test` (random savepoints compared with a serial run)
and `replayfault.test` (I/O and memory failures) run with the usual testfixture.
`test/replaystress.c` checks serializability across processes, with optional
`kill -9`. `test/replayqueue.c` checks that transactions wait for those they would
conflict with, and for no others. `test/runtime.mjs` runs with each release, in
each supported combination of runtime and platform. With the library in place, the official Node.js
tests of `node:sqlite` and Bun's tests of `bun:sqlite` give the same results as with
the built-in SQLite. With the defaults above switched off, the upstream suite gives the same
results as upstream. With them on, tests that expect `database is locked`, a
rollback journal or an exact file size fail by design.

To release, set the version in `ext/js/package.json` and in the links above, and push
a tag of the same name.

To update, merge `begin-concurrent` from https://github.com/sqlite/sqlite. The
original README follows.

---

<h1 align="center">SQLite Source Repository</h1>

This repository contains the complete source code for the
[SQLite database engine](https://sqlite.org/) going back
to 2000-05-29.  The tree includes many tests and some
documentation, though additional tests and most documentation
are managed separately.

See the [on-line documentation](https://sqlite.org/) for more information
about what SQLite is and how it works from a user's perspective.  This
README file is about the source code that goes into building SQLite,
not about how SQLite is used.

## Version Control

SQLite sources are managed using
[Fossil](https://fossil-scm.org/), a distributed version control system
that was specifically designed and written to support SQLite development.
The [Fossil repository](https://sqlite.org/src/timeline) contains the urtext.

If you are reading this on GitHub or some other Git repository or service,
then you are looking at a mirror.  The names of check-ins and
other artifacts in a Git mirror are different from the official
names for those objects.  The official names for check-ins are
found in a footer on the check-in comment for authorized mirrors.
The official check-in name can also be seen in the `manifest.uuid` file
in the root of the tree.  Always use the official name, not  the
Git-name, when communicating about an SQLite check-in.

If you pulled your SQLite source code from a secondary source and want to
verify its integrity, there are hints on how to do that in the
[Verifying Code Authenticity](#vauth) section below.

## Contacting The SQLite Developers

The preferred way to ask questions or make comments about SQLite is to
visit the [SQLite Forum](https://sqlite.org/forum) at
<https://sqlite.org/forum/>.  Anonymous postings are permitted.
Do <u>not</u> send bug reports to the main SQLite Forum.
To report bugs, post a message on the [SQLite bugs
forum](https://sqlite.org/bugs) at <https://sqlite.org/bugs>.

If you think you have found a bug that has security implications, report
it to the SQLite bugs forum anyhow.  If you really don't want to do that,
you can instead send a private email to drh at sqlite dot org.  However,
unsolicited messages sent to that email address are liable to be
copy/pasted onto the SQLite bugs forum anyhow.

## Public Domain

The SQLite source code is in the public domain.  See
<https://sqlite.org/copyright.html> for details. 

Because SQLite is in the public domain, we do not normally accept pull
requests, because if we did take a pull request, the changes in that
pull request might carry a copyright and the SQLite source code would
then no longer be fully in the public domain.

## Obtaining The SQLite Source Code

Source code tarballs or ZIP archives are available at:

  *  [Latest trunk check-in](https://sqlite.org/src/rchvdwnld/trunk).

  *  [Latest release](https://sqlite.org/src/rchvdwnld/release)

  *  For other check-ins, browse the
     [project timeline](https://sqlite.org/src/timeline?y=ci) and
     click on the check-in hash of the check-in you want to download.
     On the resulting "info" page, click one of the options to the
     right of the "**Downloads:**" label in the "**Overview**" section
     near the top.

To access sources directly using [Fossil](https://fossil-scm.org/home),
first install Fossil version 2.0 or later.
Source tarballs and precompiled binaries for Fossil are available at
<https://fossil-scm.org/home/uv/download.html>.  Fossil is
a stand-alone program.  To install, simply download or build the single
executable file and put that file someplace on your $PATH or %PATH%.
Then run commands like this:

        mkdir -p ~/sqlite
        cd ~/sqlite
        fossil open https://sqlite.org/src

The initial "fossil open" command will take two or three minutes.  Afterwards,
you can do fast, bandwidth-efficient updates to whatever versions of SQLite you
like.  Some examples:

        fossil update trunk             ;# latest trunk check-in
        fossil update release           ;# latest official release
        fossil update trunk:2024-01-01  ;# First trunk check-in after 2024-01-01
        fossil update version-3.39.0    ;# Version 3.39.0

Or type "fossil ui" to get a web-based user interface.

## Compiling for Unix-like systems

First create a directory in which to place
the build products.  It is recommended, but not required, that the
build directory be separate from the source directory.  Cd into the
build directory and then from the build directory run the configure
script found at the root of the source tree.  Then run "make".
See the [compile-for-unix.md](doc/compile-for-unix.md) document for
more detail.

For example:

        apt install gcc make tcl-dev  ;#  Install the necessary build tools
        tar xzf sqlite.tar.gz         ;#  Unpack the source tree into "sqlite"
        mkdir bld                     ;#  Build happens in a sibling directory
        cd bld                        ;#  Change to the build directory
        ../sqlite/configure           ;#  Run the configure script
        make sqlite3                  ;#  The "sqlite3" command-line tool
        make sqlite3.c                ;#  The "amalgamation" source file
        make sqldiff                  ;#  The "sqldiff" command-line tool
        #### Targets below require tcl-dev ####
        make tclextension-install     ;#  Install the SQLite TCL extension
        make test                     ;#  Run development tests
        make releasetest              ;#  Run full release tests

See the makefile for additional targets.  For debugging builds, the
core developers typically run "configure" with options like this:

        ../sqlite/configure --all --debug CFLAGS='-O0 -g'

For release builds, the core developers usually do:

        ../sqlite/configure --all

Core deliverables (sqlite3.c, sqlite3) can be built without a TCL, but
many makefile targets require a "tclsh" TCL interpreter version 8.6
or later.  The "tclextension-install" target and the test targets that follow
all require TCL development libraries too.  ("apt install tcl-dev").  It is
helpful, but is not required, to install the SQLite TCL extension (the
"tclextension-install" target) prior to running tests.  The "releasetest"
target has additional requirements, such as "valgrind".

On "make" command-lines, one can add "OPTIONS=..." to specify additional
compile-time options over and above those set by ./configure.  For example,
to compile with the SQLITE_OMIT_DEPRECATED compile-time option, one could say:

        ./configure --all
        make OPTIONS=-DSQLITE_OMIT_DEPRECATED sqlite3

The configure script uses [autosetup](https://msteveb.github.io/autosetup/).
If the configure script does not work out for you, there is a generic
makefile named "Makefile.linux-gcc" in the top directory of the source tree
that you can copy and edit to suit your needs.  Comments on the generic
makefile show what changes are needed.

## Compiling for Windows Using MSVC

On Windows, everything can be compiled with MSVC.
You will also need a working installation of TCL if you want to run tests,
though TCL is not required if you just want to build SQLite itself.
See the [compile-for-windows.md](doc/compile-for-windows.md) document for
additional information about how to install MSVC and TCL and configure your
build environment.

If you want to run tests, you need to let SQLite know the location of your
TCL library, using a command like this:

        set TCLDIR=c:\Tcl

SQLite itself does not contain any TCL code, but it does use TCL to run
tests. You may need to install TCL development libraries in order to
successfully complete some makefile targets. It is helpful, but is not
required, to install the SQLite TCL extension (the "tclextension-install"
target) prior to running tests.

The source tree contains a "make.bat" file that allows the same "make"
commands of Unix to work on Windows.  In the following, you can substitute
"nmake /f Makefile.msc" in place of "make", if you prefer to avoid this BAT
file:

        make sqlite3.exe
        make sqlite3.c
        make sqldiff.exe
        #### Targets below require TCL development libraries ####
        make tclextension-install
        make test
        make releasetest
 
There are many other makefile targets.  See comments in Makefile.msc for
details.

As with the unix Makefile, the OPTIONS=... argument can be passed on the nmake
command-line to enable new compile-time options.  For example:

        make OPTIONS=-DSQLITE_OMIT_DEPRECATED sqlite3.exe

## Source Tree Map

  *  **src/** - This directory contains the primary source code for the
     SQLite core.  For historical reasons, C-code used for testing is
     also found here.  Source files intended for testing begin with "`test`".
     The `tclsqlite3.c` and `tclsqlite3.h` files are the TCL interface
     for SQLite and are also not part of the core.

  *  **test/** - This directory and its subdirectories contains code used
     for testing.  Files that end in "`.test`" are TCL scripts that run
     tests using an augmented TCL interpreter named "testfixture".  Use
     a command like "`make testfixture`" to build that
     augmented TCL interpreter, then run individual tests using commands like
     "`testfixture test/main.test`".  This test/ subdirectory also contains
     additional C code modules and scripts for other kinds of testing.

  *  **tool/** - This directory contains programs and scripts used to
     build some of the machine-generated code that goes into the SQLite
     core, as well as to build and run tests and perform diagnostics.
     The source code to [the Lemon parser generator](./doc/lemon.html) is
     found here.  There are also TCL scripts used to build and/or transform
     source code files.  For example, the tool/mksqlite3h.tcl script reads
     the src/sqlite.h.in file and uses it as a template to construct
     the deliverable "sqlite3.h" file that defines the SQLite interface.

  *  **ext/** - Various extensions to SQLite are found under this
     directory.  For example, the FTS5 subsystem is in "ext/fts5/".
     Some of these extensions (ex: FTS3/4, FTS5, RTREE) might get built
     into the SQLite amalgamation, but not all of them.  The
     "ext/misc/" subdirectory contains an assortment of one-file extensions,
     many of which are omitted from the SQLite core, but which are included
     in the [SQLite CLI](https://sqlite.org/cli.html).
     
  *  **doc/** - Some documentation files about SQLite internals are found
     here.  Note, however, that the primary documentation designed for
     application developers and users of SQLite is in a completely separate
     repository.  Note also that the primary API documentation is derived
     from specially constructed comments in the src/sqlite.h.in file.

### Generated Source Code Files

Several of the C-language source files used by SQLite are generated from
other sources rather than being typed in manually by a programmer.  This
section will summarize those automatically-generated files.  To create all
of the automatically-generated files, simply run "make target&#95;source".
The "target&#95;source" make target will create a subdirectory "tsrc/" and
fill it with all the source files needed to build SQLite, both
manually-edited files and automatically-generated files.

The SQLite interface is defined by the **sqlite3.h** header file, which is
generated from src/sqlite.h.in, ./manifest.uuid, and ./VERSION.  The
[Tcl script](https://www.tcl.tk) at tool/mksqlite3h.tcl does the conversion.
The manifest.uuid file contains the SHA3 hash of the particular check-in
and is used to generate the SQLITE\_SOURCE\_ID macro.  The VERSION file
contains the current SQLite version number.  The sqlite3.h header is really
just a copy of src/sqlite.h.in with the source-id and version number inserted
at just the right spots. Note that comment text in the sqlite3.h file is
used to generate much of the SQLite API documentation.  The Tcl scripts
used to generate that documentation are in a separate source repository.

The SQL language parser is **parse.c** which is generated from a grammar in
the src/parse.y file.  The conversion of "parse.y" into "parse.c" is done
by the [lemon](./doc/lemon.html) LALR(1) parser generator.  The source code
for lemon is at tool/lemon.c.  Lemon uses the tool/lempar.c file as a
template for generating its parser.
Lemon also generates the **parse.h** header file, at the same time it
generates parse.c.

The **opcodes.h** header file contains macros that define the numbers
corresponding to opcodes in the "VDBE" virtual machine.  The opcodes.h
file is generated by scanning the src/vdbe.c source file.  The
Tcl script at ./mkopcodeh.tcl does this scan and generates opcodes.h.
A second Tcl script, ./mkopcodec.tcl, then scans opcodes.h to generate
the **opcodes.c** source file, which contains a reverse mapping from
opcode-number to opcode-name that is used for EXPLAIN output.

The **keywordhash.h** header file contains the definition of a hash table
that maps SQL language keywords (ex: "CREATE", "SELECT", "INDEX", etc.) into
the numeric codes used by the parse.c parser.  The keywordhash.h file is
generated by a C-language program at tool mkkeywordhash.c.

The **pragma.h** header file contains various definitions used to parse
and implement the PRAGMA statements.  The header is generated by a
script **tool/mkpragmatab.tcl**. If you want to add a new PRAGMA, edit
the **tool/mkpragmatab.tcl** file to insert the information needed by the
parser for your new PRAGMA, then run the script to regenerate the
**pragma.h** header file.

### The Amalgamation

All of the individual C source code and header files (both manually-edited
and automatically-generated) can be combined into a single big source file
**sqlite3.c** called "the amalgamation".  The amalgamation is the recommended
way of using SQLite in a larger application.  Combining all individual
source code files into a single big source code file allows the C compiler
to perform more cross-procedure analysis and generate better code.  SQLite
runs about 5% faster when compiled from the amalgamation versus when compiled
from individual source files.

The amalgamation is generated from the tool/mksqlite3c.tcl Tcl script.
First, all of the individual source files must be gathered into the tsrc/
subdirectory (using the equivalent of "make target_source") then the
tool/mksqlite3c.tcl script is run to copy them all together in just the
right order while resolving internal "#include" references.

The amalgamation source file is more than 200K lines long.  Some symbolic
debuggers (most notably MSVC) are unable to deal with files longer than 64K
lines.  To work around this, a separate Tcl script, tool/split-sqlite3c.tcl,
can be run on the amalgamation to break it up into a single small C file
called **sqlite3-all.c** that does #include on about seven other files
named **sqlite3-1.c**, **sqlite3-2.c**, ..., **sqlite3-7.c**.  In this way,
all of the source code is contained within a single translation unit so
that the compiler can do extra cross-procedure optimization, but no
individual source file exceeds 32K lines in length.

## How It All Fits Together

SQLite is modular in design.
See the [architectural description](https://sqlite.org/arch.html)
for details. Other documents that are useful in
helping to understand how SQLite works include the
[file format](https://sqlite.org/fileformat2.html) description,
the [virtual machine](https://sqlite.org/opcode.html) that runs
prepared statements, the description of
[how transactions work](https://sqlite.org/atomiccommit.html), and
the [overview of the query planner](https://sqlite.org/optoverview.html).

Decades of effort have gone into optimizing SQLite, both
for small size and high performance.  And optimizations tend to result in
complex code.  So there is a lot of complexity in the current SQLite
implementation.  It will not be the easiest library in the world to hack.

### Key source code files

  *  **sqlite.h.in** - This file defines the public interface to the SQLite
     library.  Readers will need to be familiar with this interface before
     trying to understand how the library works internally.  This file is
     really a template that is transformed into the "sqlite3.h" deliverable
     using a script invoked by the makefile.

  *  **sqliteInt.h** - this header file defines many of the data objects
     used internally by SQLite.  In addition to "sqliteInt.h", some
     subsystems inside of sQLite have their own header files.  These internal
     interfaces are not for use by applications.  They can and do change
     from one release of SQLite to the next.

  *  **parse.y** - This file describes the LALR(1) grammar that SQLite uses
     to parse SQL statements, and the actions that are taken at each step
     in the parsing process.  The file is processed by the
     [Lemon Parser Generator](./doc/lemon.html) to produce the actual C code
     used for parsing.

  *  **vdbe.c** - This file implements the virtual machine that runs
     prepared statements.  There are various helper files whose names
     begin with "vdbe".  The VDBE has access to the vdbeInt.h header file
     which defines internal data objects.  The rest of SQLite interacts
     with the VDBE through an interface defined by vdbe.h.

  *  **where.c** - This file (together with its helper files named
     by "where*.c") analyzes the WHERE clause and generates
     virtual machine code to run queries efficiently.  This file is
     sometimes called the "query optimizer".  It has its own private
     header file, whereInt.h, that defines data objects used internally.

  *  **btree.c** - This file contains the implementation of the B-Tree
     storage engine used by SQLite.  The interface to the rest of the system
     is defined by "btree.h".  The "btreeInt.h" header defines objects
     used internally by btree.c and not published to the rest of the system.

  *  **pager.c** - This file contains the "pager" implementation, the
     module that implements transactions.  The "pager.h" header file
     defines the interface between pager.c and the rest of the system.

  *  **os_unix.c** and **os_win.c** - These two files implement the interface
     between SQLite and the underlying operating system using the run-time
     pluggable VFS interface.

  *  **shell.c.in** - This file is not part of the core SQLite library.  This
     is the file that, when linked against sqlite3.a, generates the
     "sqlite3.exe" command-line shell.  The "shell.c.in" file is transformed
     into "shell.c" as part of the build process.

  *  **tclsqlite.c** - This file implements the Tcl bindings for SQLite.  It
     is not part of the core SQLite library.  But as most of the tests in this
     repository are written in Tcl, the Tcl language bindings are important.

  *  **test\*.c** - Files in the src/ folder that begin with "test" go into
     building the "testfixture.exe" program.  The testfixture.exe program is
     an enhanced Tcl shell.  The testfixture.exe program runs scripts in the
     test/ folder to validate the core SQLite code.  The testfixture program
     (and some other test programs too) is built and run when you type
     "make test".

  *  **VERSION**, **manifest**, **manifest.tags**, and **manifest.uuid** -
     These files define the current SQLite version number. The "VERSION" file
     is human generated, but the "manifest", "manifest.tags", and
     "manifest.uuid" files are automatically generated by the
     [Fossil version control system](https://fossil-scm.org/).

There are many other source files.  Each has a succinct header comment that
describes its purpose and role within the larger system.

<a name="vauth"></a>
## Verifying Code Authenticity

The `manifest` file at the root directory of the source tree
contains either a SHA3-256 hash or a SHA1 hash
for every source file in the repository.
The name of the version of the entire source tree is just the
SHA3-256 hash of the `manifest` file itself, possibly with the
last line of that file omitted if the last line begins with
"`# Remove this line`".
The `manifest.uuid` file should contain the SHA3-256 hash of the
`manifest` file. If all of the above hash comparisons are correct, then
you can be confident that your source tree is authentic and unadulterated.
Details on the format for the `manifest` files are available
[on the Fossil website](https://fossil-scm.org/home/doc/trunk/www/fileformat.wiki#manifest).

The process of checking source code authenticity is automated by the 
makefile:

>   make verify-source

Using the makefile to verify source integrity is good for detecting
accidental changes to the source tree, but malicious changes could be
hidden by also modifying the makefiles.

## Contacts

The main SQLite website is [https://sqlite.org/](https://sqlite.org/)
with geographically distributed backups at
[https://www2.sqlite.org/](https://www2.sqlite.org) and
[https://www3.sqlite.org/](https://www3.sqlite.org).

Contact the SQLite developers through the
[SQLite Forum](https://sqlite.org/forum/).  In an emergency, you
can send private email to the lead developer at drh at sqlite dot org.
