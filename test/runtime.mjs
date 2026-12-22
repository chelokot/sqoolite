// Check a released library with the SQLite API of Bun, Node.js or Deno, using
// nothing but defaults. Eight processes increment a row of their own and one
// that they share, while the event loop does something else in between.
import { spawn } from "node:child_process";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { argv, execArgv, execPath, exit } from "node:process";
import { setTimeout as sleep } from "node:timers/promises";
import { fileURLToPath } from "node:url";

const PROCESSES = 8;
const TRANSACTIONS = 40;

async function openDatabase(path) {
  if (globalThis.Deno) return new (await import("jsr:@db/sqlite@0.13.0")).Database(path);
  if (globalThis.Bun) return new (await import("bun:sqlite")).Database(path);
  return new (await import("node:sqlite")).DatabaseSync(path);
}

async function increment(db, id) {
  db.exec("BEGIN");
  const { n } = db.prepare("SELECT n FROM t WHERE id = ?").get(id);
  await sleep(2);
  db.prepare("UPDATE t SET n = ? WHERE id = ?").run(n + 1, id);
  db.exec("COMMIT");
}

const [path, worker] = argv.slice(2);
if (worker) {
  const db = await openDatabase(path);
  for (let i = 0; i < TRANSACTIONS; i++) {
    await increment(db, 0);
    await increment(db, Number(worker));
  }
  db.close();
  exit(0);
}

const directory = mkdtempSync(join(tmpdir(), "sqoolite-"));
const file = join(directory, "test.db");
const db = await openDatabase(file);
if (db.prepare("PRAGMA replay").get()?.replay !== 1) throw new Error("This is not sqoolite");
db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, n INTEGER)");
for (let id = 0; id <= PROCESSES; id++) db.exec(`INSERT INTO t VALUES (${id}, 0)`);

const flags = globalThis.Deno ? ["run", "-A"] : execArgv;
const codes = await Promise.all(
  Array.from({ length: PROCESSES }, (_, i) =>
    new Promise((resolve) =>
      spawn(String(execPath), [...flags, fileURLToPath(import.meta.url), file, String(i + 1)], { stdio: "inherit" })
        .on("exit", resolve)
    )),
);
const rows = db.prepare("SELECT n FROM t ORDER BY id").all().map((row) => row.n);
db.close();
rmSync(directory, { recursive: true });

const expected = [PROCESSES * TRANSACTIONS, ...Array(PROCESSES).fill(TRANSACTIONS)];
if (codes.some((code) => code !== 0) || String(rows) !== String(expected)) {
  throw new Error(`exit codes ${codes}, rows ${rows}, expected ${expected}`);
}
console.log(`ok: ${2 * PROCESSES * TRANSACTIONS} transactions, no errors`);
