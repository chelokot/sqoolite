import { CString, dlopen, ptr, toArrayBuffer, type Pointer } from "bun:ffi";
import { errorNames } from "./errors";

const SQLITE_OK = 0;
const SQLITE_ERROR = 1;
const SQLITE_BUSY = 5;
const SQLITE_ROW = 100;
const SQLITE_DONE = 101;

const SQLITE_INTEGER = 1;
const SQLITE_FLOAT = 2;
const SQLITE_TEXT = 3;
const SQLITE_BLOB = 4;
const UNBOUND = 0;
const BOUND_NULL = 5;
const ASCII = 6;
const TEXT16 = 7;

const CELL_SIZE = 16;
const CELL_WORDS = CELL_SIZE / 4;
const CELL_DOUBLES = CELL_SIZE / 8;
const BATCH_ROWS = 256;

const SAFE_INTEGERS = 1 << 1;
const STRICT = 1 << 2;
const OWNED_BY_DATABASE = 1 << 3;

const PREPARE_PERSISTENT = 1;
const MAX_PREPARE_FLAG = 7;
const DBCONFIG_ENABLE_LOAD_EXTENSION = 1005;
const CHECKPOINT_TRUNCATE = 3;
const DBCONFIG_DEFENSIVE = 1010;
const OPEN_READWRITE_CREATE = 6;
const DESERIALIZE_FREEONCLOSE_RESIZEABLE = 3;

const library = dlopen(process.env.SQOOLITE_PATH ?? `${import.meta.dir}/libsqoolite.so`, {
  sqlite3_open_v2: { args: ["ptr", "ptr", "i32", "ptr"], returns: "i32" },
  sqlite3_close: { args: ["ptr"], returns: "i32" },
  sqlite3_close_v2: { args: ["ptr"], returns: "i32" },
  sqlite3_extended_result_codes: { args: ["ptr", "i32"], returns: "i32" },
  sqlite3_db_config: { args: ["ptr", "i32", "i32", "ptr"], returns: "i32" },
  sqlite3_extended_errcode: { args: ["ptr"], returns: "i32" },
  sqlite3_error_offset: { args: ["ptr"], returns: "i32" },
  sqlite3_errmsg: { args: ["ptr"], returns: "ptr" },
  sqlite3_errstr: { args: ["i32"], returns: "ptr" },
  sqlite3_free: { args: ["ptr"], returns: "void" },
  sqlite3_malloc64: { args: ["u64"], returns: "ptr" },
  sqlite3_prepare_v3: { args: ["ptr", "ptr", "i32", "u32", "ptr", "ptr"], returns: "i32" },
  sqlite3_finalize: { args: ["ptr"], returns: "i32" },
  sqlite3_reset: { args: ["ptr"], returns: "i32" },
  sqlite3_stmt_busy: { args: ["ptr"], returns: "i32" },
  sqlite3_stmt_readonly: { args: ["ptr"], returns: "i32" },
  sqlite3_changes: { args: ["ptr"], returns: "i32" },
  sqlite3_get_autocommit: { args: ["ptr"], returns: "i32" },
  sqlite3_bind_parameter_count: { args: ["ptr"], returns: "i32" },
  sqlite3_bind_parameter_name: { args: ["ptr", "i32"], returns: "ptr" },
  sqlite3_column_count: { args: ["ptr"], returns: "i32" },
  sqlite3_column_name: { args: ["ptr", "i32"], returns: "ptr" },
  sqlite3_column_decltype: { args: ["ptr", "i32"], returns: "ptr" },
  sqlite3_expanded_sql: { args: ["ptr"], returns: "ptr" },
  sqlite3_load_extension: { args: ["ptr", "ptr", "ptr", "ptr"], returns: "i32" },
  sqlite3_wal_checkpoint_v2: { args: ["ptr", "ptr", "i32", "ptr", "ptr"], returns: "i32" },
  sqlite3_busy_timeout: { args: ["ptr", "i32"], returns: "i32" },
  sqlite3_file_control: { args: ["ptr", "ptr", "i32", "ptr"], returns: "i32" },
  sqlite3_serialize: { args: ["ptr", "ptr", "ptr", "u32"], returns: "ptr" },
  sqlite3_deserialize: { args: ["ptr", "ptr", "ptr", "i64", "i64", "u32"], returns: "i32" },
  sqoolite_fetch: { args: ["ptr", "ptr"], returns: "void" },
  sqoolite_bind: { args: ["ptr", "ptr", "i32"], returns: "i32" },
  sqoolite_run: { args: ["ptr", "ptr"], returns: "i32" },
}).symbols;

type Value = string | number | bigint | boolean | null | undefined | NodeJS.TypedArray | DataView;
type Bindings = Value[] | Record<string, Value>;
type Row = Record<string, unknown>;
type RowReader = (cell: number) => Row;

interface Connection {
  pointer: Pointer | null;
  closed: boolean;
  statements: Set<StatementState>;
}

interface StatementState {
  pointer: Pointer | null;
  connection: Connection;
  ownedByDatabase: boolean;
  finalizedByClose: boolean;
}

class SharedBuffer {
  bytes!: Buffer;
  words!: Uint32Array;
  doubles!: Float64Array;
  integers!: BigInt64Array;
  pointer!: Pointer;

  constructor(size: number) {
    this.resize(size);
  }

  resize(size: number) {
    const memory = new ArrayBuffer(Math.ceil(size / 8) * 8);
    this.bytes = Buffer.from(memory);
    this.words = new Uint32Array(memory);
    this.doubles = new Float64Array(memory);
    this.integers = new BigInt64Array(memory);
    this.pointer = ptr(memory);
  }
}

const rows = new SharedBuffer(0);
const parameters = new SharedBuffer(16 * 1024);
const fetched = new Int32Array(new ArrayBuffer(48));
const BUFFER_SIZE = 2;
const MAX_ROWS = 3;
const IS_PENDING = 4;
const AS_DOUBLE = 5;
const STATUS = 6;
const ROW_COUNT = 7;
const COLUMN_COUNT = 8;
const REQUIRED_SIZE = 9;
const SCHEMA = 10;
const fetchedPointer = ptr(fetched);

function resizeRows(size: number) {
  rows.resize(size);
  new BigUint64Array(fetched.buffer, 0, 1)[0] = BigInt(rows.pointer);
  fetched[BUFFER_SIZE] = rows.bytes.length;
}
resizeRows(256 * 1024);

const ran = new BigInt64Array(new ArrayBuffer(16));
const ranPointer = ptr(ran);
const outPointers = new BigUint64Array(new ArrayBuffer(16));
const outPointersPointer = ptr(outPointers);

export const lastRun: { changes: number; lastInsertRowid: number | bigint } = { changes: 0, lastInsertRowid: 0 };

const text = (pointer: Pointer | null) => (pointer ? new CString(pointer).toString() : "");
const cstring = (value: string) => Buffer.from(`${value}\0`);
const takePointer = (index: number) => (Number(outPointers[index]) || null) as Pointer | null;

function sqliteError(database: Pointer) {
  const code = library.sqlite3_extended_errcode(database);
  const error = new Error(text(library.sqlite3_errmsg(database)));
  const readOnly = { enumerable: true, writable: false, configurable: false };
  Object.defineProperty(error, "name", { value: "SQLiteError", writable: true, configurable: true });
  Object.defineProperty(error, "errno", { value: code, ...readOnly });
  Object.defineProperty(error, "byteOffset", { value: library.sqlite3_error_offset(database), ...readOnly });
  const name = errorNames[code];
  if (name) Object.defineProperty(error, "code", { value: name, ...readOnly });
  return error;
}

function readValue(cell: number) {
  const word = cell * CELL_WORDS;
  const double = cell * CELL_DOUBLES + 1;
  switch (rows.words[word]) {
    case SQLITE_INTEGER:
    case SQLITE_FLOAT:
      return rows.doubles[double];
    case ASCII: {
      const offset = rows.doubles[double]!;
      return rows.bytes.latin1Slice(offset, offset + rows.words[word + 1]!);
    }
    case SQLITE_TEXT: {
      const offset = rows.doubles[double]!;
      return rows.bytes.utf8Slice(offset, offset + rows.words[word + 1]!);
    }
    case SQLITE_BLOB: {
      const offset = rows.doubles[double]!;
      return new Uint8Array(rows.bytes.subarray(offset, offset + rows.words[word + 1]!));
    }
    default:
      return null;
  }
}

function readSafeValue(cell: number) {
  return rows.words[cell * CELL_WORDS] === SQLITE_INTEGER ? rows.integers[cell * CELL_DOUBLES + 1] : readValue(cell);
}

function readBytes(cell: number) {
  const type = rows.words[cell * CELL_WORDS];
  if (type === SQLITE_INTEGER || type === SQLITE_FLOAT) {
    const offset = cell * CELL_SIZE + 8;
    return new Uint8Array(rows.bytes.subarray(offset, offset + 8));
  }
  if (type === ASCII || type === SQLITE_TEXT || type === SQLITE_BLOB) {
    const offset = rows.doubles[cell * CELL_DOUBLES + 1]!;
    return new Uint8Array(rows.bytes.subarray(offset, offset + rows.words[cell * CELL_WORDS + 1]!));
  }
  return null;
}

const rowReaders = new Map<string, RowReader>();

function createRowReader(names: string[], safeIntegers: boolean, prototype: object | null): RowReader {
  const key = `${safeIntegers ? 1 : 0}${JSON.stringify(names)}`;
  const cached = prototype ? undefined : rowReaders.get(key);
  if (cached) return cached;
  const columns = names
    .map((name, index) => ({ name: JSON.stringify(name), index, last: names.lastIndexOf(name) === index }))
    .filter(column => column.last);
  const body = prototype
    ? `const row = Object.create(prototype);
       ${columns
         .map(
           ({ name, index }) =>
             `Object.defineProperty(row, ${name}, { value: read(cell + ${index}), writable: true, enumerable: true, configurable: true });`,
         )
         .join("\n")}
       return row;`
    : `return { ${columns.map(({ name, index }) => `[${name}]: read(cell + ${index})`).join(", ")} };`;
  const reader = new Function("read", "prototype", `return cell => { ${body} };`)(
    safeIntegers ? readSafeValue : readValue,
    prototype,
  ) as RowReader;
  if (!prototype) rowReaders.set(key, reader);
  return reader;
}

class ParameterWriter {
  end = 0;

  start(count: number) {
    this.end = count * CELL_SIZE;
    this.reserve(0);
  }

  reserve(size: number) {
    if (this.end + size <= parameters.bytes.length) return;
    const previous = parameters.bytes;
    parameters.resize((this.end + size) * 2);
    parameters.bytes.set(previous);
  }

  skip(index: number) {
    parameters.words[index * CELL_WORDS] = UNBOUND;
  }

  write(index: number, value: Value, safeIntegers: boolean) {
    const word = index * CELL_WORDS;
    const double = index * CELL_DOUBLES + 1;
    switch (typeof value) {
      case "undefined":
        parameters.words[word] = BOUND_NULL;
        return;
      case "boolean":
        parameters.words[word] = SQLITE_INTEGER;
        parameters.integers[double] = value ? 1n : 0n;
        return;
      case "number":
        if (value === (value | 0) && !Object.is(value, -0)) {
          parameters.words[word] = SQLITE_INTEGER;
          parameters.words[word + 2] = value;
          parameters.words[word + 3] = value < 0 ? 0xffffffff : 0;
        } else if (Number.isInteger(value) && value >= -(2 ** 51) && value < 2 ** 51 && !Object.is(value, -0)) {
          parameters.words[word] = SQLITE_INTEGER;
          parameters.integers[double] = BigInt(value);
        } else {
          parameters.words[word] = SQLITE_FLOAT;
          parameters.doubles[double] = value;
        }
        return;
      case "bigint":
        if (safeIntegers && BigInt.asIntN(64, value) !== value) {
          throw new RangeError(`BigInt value '${value}' is out of range`);
        }
        parameters.words[word] = SQLITE_INTEGER;
        parameters.integers[double] = value;
        return;
      case "string": {
        this.reserve(value.length * 3);
        const size = parameters.bytes.utf8Write(value, this.end);
        if (size === value.length || value.isWellFormed()) {
          this.finish(word, double, SQLITE_TEXT, size);
        } else {
          this.finish(word, double, TEXT16, parameters.bytes.utf16leWrite(value, this.end));
        }
        return;
      }
    }
    if (value === null) {
      parameters.words[word] = BOUND_NULL;
    } else if (ArrayBuffer.isView(value)) {
      this.reserve(value.byteLength);
      parameters.bytes.set(new Uint8Array(value.buffer, value.byteOffset, value.byteLength), this.end);
      this.finish(word, double, SQLITE_BLOB, value.byteLength);
    } else {
      throw new TypeError("Binding expected string, TypedArray, boolean, number, bigint or null");
    }
  }

  finish(word: number, double: number, type: number, size: number) {
    parameters.words[word] = type;
    parameters.words[word + 1] = size;
    parameters.doubles[double] = this.end;
    this.end += size;
  }
}

const writer = new ParameterWriter();

const snapshot = (value: Value) =>
  ArrayBuffer.isView(value)
    ? new Uint8Array(new Uint8Array(value.buffer as ArrayBuffer, value.byteOffset, value.byteLength))
    : value;

interface ParameterNames {
  count: number;
  names: (string | null)[];
}

const loadParameterNames = (statement: Pointer): ParameterNames => {
  const count = library.sqlite3_bind_parameter_count(statement);
  const names = Array.from({ length: count }, (_, index) => {
    const name = library.sqlite3_bind_parameter_name(statement, index + 1);
    return name ? text(name) : null;
  });
  return { count, names };
};

function bindValues(
  statement: Pointer,
  { count, names }: ParameterNames,
  values: unknown,
  internalFlags: number,
  assertAlive: () => void,
) {
  if (values === null || typeof values !== "object") throw new TypeError("Expected object or array");
  const safeIntegers = (internalFlags & SAFE_INTEGERS) !== 0;
  const collected: Value[] = [];
  const present: boolean[] = [];
  if (Array.isArray(values)) {
    if (values.length === 0) {
      writer.start(0);
      library.sqoolite_bind(statement, parameters.pointer, 0);
      return;
    }
    if (values.length !== count) {
      throw new Error(`SQLite query expected ${count} values, received ${values.length}`);
    }
    for (let index = 0; index < count; index++) {
      collected.push(snapshot(values[index]));
      present.push(true);
    }
    assertAlive();
  } else {
    const strict = (internalFlags & STRICT) !== 0;
    const named = values as Record<string, Value>;
    const isOnlyIndexed = names.every(name => name === null);
    const isNumbered = strict && names.some(name => name !== null && /^.\d+$/.test(name));
    for (let index = 0; index < count; index++) {
      const name = names[index]!;
      const trimmed = name !== null && strict ? name.slice(1) : name;
      const isNumber = isNumbered && trimmed !== null && /^\d+$/.test(trimmed);
      const key = trimmed === null ? String(index) : isNumber ? String(Number(trimmed) - 1) : trimmed;
      const exists = Object.hasOwn(named, key);
      const value = exists ? named[key] : undefined;
      assertAlive();
      if (!exists && strict) {
        const label = isNumbered ? (name ?? `?${index + 1}`) : (trimmed ?? (isOnlyIndexed ? index + 1 : index));
        throw new Error(`Missing parameter "${label}"`);
      }
      collected.push(snapshot(value));
      present.push(exists);
    }
  }
  writer.start(count);
  for (let index = 0; index < count; index++) {
    if (present[index]) writer.write(index, collected[index], safeIntegers);
    else writer.skip(index);
  }
  const status = library.sqoolite_bind(statement, parameters.pointer, count);
  if (status !== SQLITE_OK) throw new Error(text(library.sqlite3_errstr(status)));
}

const leakedStatements = new FinalizationRegistry<StatementState>(state => finalizeStatement(state));
const leakedConnections = new FinalizationRegistry<Connection>(connection => closeConnection(connection, false));

function closeIfDrained(connection: Connection) {
  if (connection.closed && connection.pointer && connection.statements.size === 0) {
    library.sqlite3_close_v2(connection.pointer);
    connection.pointer = null;
  }
}

function finalizeStatement(state: StatementState) {
  if (state.pointer === null) return;
  library.sqlite3_finalize(state.pointer);
  state.pointer = null;
  state.connection.statements.delete(state);
  closeIfDrained(state.connection);
}

function closeConnection(connection: Connection, force: boolean) {
  if (connection.pointer === null || (connection.closed && !force)) return;
  for (const state of connection.statements) {
    if (!force && !state.ownedByDatabase) continue;
    if (state.pointer) library.sqlite3_finalize(state.pointer);
    state.pointer = null;
    state.finalizedByClose = true;
    connection.statements.delete(state);
  }
  connection.closed = true;
  if (connection.statements.size > 0) return;
  const pointer = connection.pointer;
  const status = force ? library.sqlite3_close(pointer) : library.sqlite3_close_v2(pointer);
  if ((status & 0xff) === SQLITE_BUSY) library.sqlite3_close_v2(pointer);
  connection.pointer = null;
}

export class NativeStatement {
  #state: StatementState;
  #database: Pointer;
  #parameters: ParameterNames;
  #flags: number;
  #prototype: object | null = null;
  #reader: RowReader | null = null;
  #schema = -1;
  #hasExecuted = false;
  #isPending = false;

  constructor(connection: Connection, pointer: Pointer, flags: number) {
    this.#state = {
      pointer,
      connection,
      ownedByDatabase: (flags & OWNED_BY_DATABASE) !== 0,
      finalizedByClose: false,
    };
    this.#database = connection.pointer!;
    this.#flags = flags;
    this.#parameters = loadParameterNames(pointer);
    connection.statements.add(this.#state);
    leakedStatements.register(this, this.#state, this.#state);
  }

  #open() {
    const { pointer } = this.#state;
    if (pointer === null) {
      throw new Error(this.#state.finalizedByClose ? "Database has closed" : "Statement has finalized");
    }
    return pointer;
  }

  #start(args: unknown[]) {
    const statement = this.#open();
    this.#isPending = false;
    if (library.sqlite3_reset(statement) !== SQLITE_OK) throw sqliteError(this.#database);
    if (args.length > 0) this.bind(args[0]);
    this.#hasExecuted = true;
    return statement;
  }

  bind(values: unknown) {
    bindValues(this.#open(), this.#parameters, values, this.#flags, () => void this.#open());
  }

  #fetch(statement: Pointer, maxRows: number, safe: boolean) {
    for (;;) {
      fetched[MAX_ROWS] = maxRows;
      fetched[IS_PENDING] = this.#isPending ? 1 : 0;
      fetched[AS_DOUBLE] = safe ? 0 : 1;
      library.sqoolite_fetch(statement, fetchedPointer);
      this.#isPending = fetched[REQUIRED_SIZE]! > 0;
      if (fetched[ROW_COUNT]! > 0 || !this.#isPending) return;
      resizeRows(fetched[REQUIRED_SIZE]! * 2);
    }
  }

  #check(statement: Pointer) {
    const status = fetched[STATUS]!;
    if (status !== SQLITE_ROW && status !== SQLITE_DONE) this.#fail(statement);
  }

  #fail(statement: Pointer): never {
    const error = sqliteError(this.#database);
    library.sqlite3_reset(statement);
    throw error;
  }

  #currentReader() {
    if (this.#reader === null || fetched[SCHEMA] !== this.#schema) {
      this.#schema = fetched[SCHEMA]!;
      this.#reader = createRowReader(this.columns, (this.#flags & SAFE_INTEGERS) !== 0, this.#prototype);
    }
    return this.#reader;
  }

  #collect<Result>(args: unknown[], safe: boolean, createReader: () => (cell: number) => Result) {
    const statement = this.#start(args);
    const result: Result[] = [];
    do {
      this.#fetch(statement, BATCH_ROWS, safe);
      const count = fetched[ROW_COUNT]!;
      const columns = fetched[COLUMN_COUNT]!;
      const isLast = fetched[STATUS] !== SQLITE_ROW;
      if (count > 0) {
        const read = createReader();
        for (let row = 0; row < count; row++) result.push(read(row * columns));
        this.#open();
      }
      if (isLast) break;
    } while (true);
    this.#check(statement);
    return result;
  }

  run(...args: unknown[]) {
    const statement = this.#start(args);
    const status = library.sqoolite_run(statement, ranPointer);
    if (status !== SQLITE_DONE) this.#fail(statement);
    lastRun.changes = Number(ran[0]);
    lastRun.lastInsertRowid = this.safeIntegers ? ran[1]! : Number(ran[1]);
  }

  get(...args: unknown[]) {
    const statement = this.#start(args);
    this.#fetch(statement, 1, this.safeIntegers);
    const row = fetched[ROW_COUNT]! > 0 ? this.#currentReader()(0) : null;
    if (fetched[STATUS] === SQLITE_ROW) {
      const status = library.sqoolite_run(statement, ranPointer);
      if (status !== SQLITE_DONE) this.#fail(statement);
    } else {
      this.#check(statement);
    }
    return row;
  }

  all(...args: unknown[]) {
    return this.#collect(args, this.safeIntegers, () => this.#currentReader());
  }

  iterate(...args: unknown[]) {
    const statement = this.#open();
    if (!library.sqlite3_stmt_busy(statement)) {
      this.#isPending = false;
      if (library.sqlite3_reset(statement) !== SQLITE_OK) throw sqliteError(this.#database);
    }
    if (args.length > 0) this.bind(args[0]);
    this.#hasExecuted = true;
    this.#fetch(statement, 1, this.safeIntegers);
    if (fetched[ROW_COUNT]! > 0) return this.#currentReader()(0);
    this.#check(statement);
    return null;
  }

  values(...args: unknown[]) {
    const read = this.safeIntegers ? readSafeValue : readValue;
    const result = this.#collect(args, this.safeIntegers, () => this.#arrayReader(read));
    return result.length === 0 && fetched[COLUMN_COUNT] === 0 ? null : result;
  }

  raw(...args: unknown[]) {
    const result = this.#collect(args, true, () => this.#arrayReader(readBytes));
    return result.length === 0 && fetched[COLUMN_COUNT] === 0 ? null : result;
  }

  #arrayReader(read: (cell: number) => unknown) {
    const columns = fetched[COLUMN_COUNT]!;
    return (cell: number) => {
      const row = new Array(columns);
      for (let column = 0; column < columns; column++) row[column] = read(cell + column);
      return row;
    };
  }

  as(constructor: unknown) {
    this.#open();
    if (constructor === undefined || constructor === Object) {
      this.#prototype = null;
    } else if (constructor === null || (typeof constructor !== "function" && typeof constructor !== "object")) {
      throw new TypeError("Expected class to be a constructor or undefined");
    } else if (typeof constructor !== "function") {
      throw new TypeError("Expected a constructor");
    } else if (!("prototype" in constructor)) {
      throw new TypeError(
        Function.prototype.toString.call(constructor).startsWith("class")
          ? "Expected constructor to have a prototype"
          : "Expected a constructor",
      );
    } else if (constructor.prototype === null || typeof constructor.prototype !== "object") {
      throw new TypeError("Expected a constructor prototype to be an object");
    } else {
      this.#prototype = constructor.prototype;
    }
    this.#reader = null;
  }

  finalize() {
    leakedStatements.unregister(this.#state);
    finalizeStatement(this.#state);
  }

  toString() {
    const expanded = this.#state.pointer && library.sqlite3_expanded_sql(this.#state.pointer);
    if (!expanded) return "";
    const result = text(expanded);
    library.sqlite3_free(expanded);
    return result;
  }

  get isFinalized() {
    return this.#state.pointer === null;
  }

  get columns() {
    const statement = this.#open();
    return Array.from({ length: library.sqlite3_column_count(statement) }, (_, index) =>
      text(library.sqlite3_column_name(statement, index)),
    );
  }

  get columnsCount() {
    return library.sqlite3_column_count(this.#open());
  }

  get paramsCount() {
    this.#open();
    return this.#parameters.count;
  }

  get columnTypes() {
    const statement = this.#open();
    if (!library.sqlite3_stmt_readonly(statement)) {
      throw new Error(
        "columnTypes is not available for non-read-only statements (INSERT, UPDATE, DELETE, etc.)",
      );
    }
    this.#isPending = false;
    if (library.sqlite3_reset(statement) !== SQLITE_OK) throw sqliteError(this.#database);
    this.#fetch(statement, 1, true);
    this.#check(statement);
    const hasRow = fetched[ROW_COUNT]! > 0;
    const names = ["NULL", "INTEGER", "FLOAT", "TEXT", "BLOB", "NULL", "TEXT"];
    const types = Array.from({ length: fetched[COLUMN_COUNT]! }, (_, column) =>
      hasRow ? names[rows.words[column * CELL_WORDS]!]! : "NULL",
    );
    library.sqlite3_reset(statement);
    return types;
  }

  get declaredTypes() {
    const statement = this.#open();
    if (!this.#hasExecuted) throw new Error("Statement must be executed before accessing declaredTypes");
    return Array.from({ length: library.sqlite3_column_count(statement) }, (_, index) => {
      const type = library.sqlite3_column_decltype(statement, index);
      return type ? text(type) : null;
    });
  }

  get safeIntegers() {
    this.#open();
    return (this.#flags & SAFE_INTEGERS) !== 0;
  }

  set safeIntegers(value: boolean) {
    this.#open();
    this.#flags = value ? this.#flags | SAFE_INTEGERS : this.#flags & ~SAFE_INTEGERS;
    this.#reader = null;
  }
}

const connections: Connection[] = [];

process.on("exit", () => {
  for (const { pointer } of connections) {
    if (pointer === null) continue;
    library.sqlite3_busy_timeout(pointer, 0);
    library.sqlite3_wal_checkpoint_v2(pointer, null, CHECKPOINT_TRUNCATE, null, null);
    library.sqlite3_close_v2(pointer);
  }
});

function configure(database: Pointer) {
  library.sqlite3_db_config(database, DBCONFIG_ENABLE_LOAD_EXTENSION, 1, null);
  library.sqlite3_db_config(database, DBCONFIG_DEFENSIVE, 1, null);
}

function register(pointer: Pointer) {
  return connections.push({ pointer, closed: false, statements: new Set() }) - 1;
}

function openPointer(connection: Connection | undefined, message: string) {
  if (!connection) throw new Error("Invalid database handle");
  if (connection.pointer === null || connection.closed) throw new Error(message);
  return connection.pointer;
}

export const native = {
  open(filename: string, flags: number, owner: object) {
    const status = library.sqlite3_open_v2(cstring(filename), outPointersPointer, flags, null);
    const pointer = takePointer(0)!;
    if (status !== SQLITE_OK) {
      const error = sqliteError(pointer);
      library.sqlite3_close(pointer);
      throw error;
    }
    library.sqlite3_extended_result_codes(pointer, 1);
    configure(pointer);
    const handle = register(pointer);
    leakedConnections.register(owner, connections[handle]!);
    return handle;
  },

  deserialize(serialized: NodeJS.TypedArray, openFlags: number, deserializeFlags: number) {
    if (serialized.byteLength === 0) throw new Error("ArrayBuffer must not be empty");
    const size = serialized.byteLength;
    const data = library.sqlite3_malloc64(size);
    if (!data) throw new Error("Failed to allocate memory");
    new Uint8Array(toArrayBuffer(data, 0, size)).set(
      new Uint8Array(serialized.buffer, serialized.byteOffset, size),
    );
    library.sqlite3_open_v2(cstring(":memory:"), outPointersPointer, OPEN_READWRITE_CREATE | openFlags, null);
    const pointer = takePointer(0)!;
    configure(pointer);
    const status = library.sqlite3_deserialize(
      pointer,
      cstring("main"),
      data,
      size,
      size,
      DESERIALIZE_FREEONCLOSE_RESIZEABLE | deserializeFlags,
    );
    if (status !== SQLITE_OK) {
      library.sqlite3_close(pointer);
      throw new Error(
        status === SQLITE_BUSY
          ? "SQLITE_BUSY"
          : status === SQLITE_ERROR
            ? "unable to deserialize database"
            : text(library.sqlite3_errstr(status)),
      );
    }
    return register(pointer);
  },

  isInTransaction(handle: number) {
    return library.sqlite3_get_autocommit(openPointer(connections[handle], "Database has closed")) === 0;
  },

  loadExtension(handle: number, name: string, entryPoint?: string) {
    const database = openPointer(connections[handle], "Can't do this on a closed database");
    outPointers[0] = 0n;
    const entry = entryPoint ? cstring(entryPoint) : null;
    if (library.sqlite3_load_extension(database, cstring(name), entry, outPointersPointer) !== SQLITE_OK) {
      const message = takePointer(0);
      const error = new Error(text(message ?? library.sqlite3_errmsg(database)));
      if (message) library.sqlite3_free(message);
      throw error;
    }
  },

  serialize(handle: number, name: string) {
    const schema = cstring(name);
    const database = openPointer(connections[handle], "Can't do this on a closed database");
    outPointers[0] = 0n;
    const data = library.sqlite3_serialize(database, schema, outPointersPointer, 0);
    const size = Number(BigInt.asIntN(64, outPointers[0]));
    if (!data) {
      if (size) throw new Error("Out of memory");
      return Buffer.alloc(0);
    }
    const result = Buffer.from(new Uint8Array(toArrayBuffer(data, 0, size)));
    library.sqlite3_free(data);
    return result;
  },

  fcntl(handle: number, name: string | null, operation: number, argument: unknown) {
    if (typeof operation !== "number") throw new Error("Expected number");
    const connection = connections[handle];
    if (!connection) throw new Error("Invalid database handle");
    if (connection.pointer === null || connection.closed) return undefined;
    let result: NodeJS.TypedArray | DataView | null;
    if (ArrayBuffer.isView(argument)) {
      if (argument.byteLength < 8) throw new Error("TypedArray must be at least 8 bytes");
      result = argument;
    } else if (typeof argument === "number") {
      result = new BigInt64Array([BigInt(argument | 0)]);
    } else if (argument === null) {
      result = null;
    } else {
      throw new Error("Expected result to be a number, null or a TypedArray");
    }
    const status = library.sqlite3_file_control(connection.pointer, name === null ? null : cstring(name), operation, result);
    if (status === SQLITE_ERROR) throw sqliteError(connection.pointer);
    return status;
  },

  prepare(handle: number, sql: string, values: unknown, prepareFlags: number, internalFlags: number) {
    const connection = connections[handle];
    if (!connection) throw new RangeError("Invalid database handle");
    if (connection.pointer === null || connection.closed) throw new RangeError("Cannot use a closed database");
    if (typeof sql !== "string") throw new Error("Expected SQL string");
    if (sql.length === 0) throw new RangeError("Invalid SQL statement");
    if (prepareFlags < 0 || prepareFlags > MAX_PREPARE_FLAG) throw new RangeError("Invalid prepare flags");
    const source = Buffer.from(sql);
    const status = library.sqlite3_prepare_v3(
      connection.pointer,
      source.length ? source : cstring(""),
      source.length,
      prepareFlags,
      outPointersPointer,
      null,
    );
    if (status !== SQLITE_OK) throw sqliteError(connection.pointer);
    const pointer = takePointer(0);
    if (!pointer) throw new RangeError("Invalid SQL statement");
    const statement = new NativeStatement(connection, pointer, internalFlags);
    if (values !== null && typeof values === "object") {
      try {
        statement.bind(values);
      } catch (error) {
        statement.finalize();
        throw error;
      }
    }
    return statement;
  },

  run(handle: number, internalFlags: number, sql: string, ...args: unknown[]) {
    const connection = connections[handle];
    const database = openPointer(connection, "Database has closed");
    if (typeof sql !== "string") throw new Error("Expected SQL string");
    if (sql.length === 0) throw new Error("SQL string mustn't be blank");
    const source = Buffer.from(`${sql}\0`);
    const start = ptr(source);
    const end = source.length - 1;
    const values = args[0];
    let offset = 0;
    let changes = 0;
    let hasBound = false;
    let hasRun = false;
    while (offset < end) {
      const status = library.sqlite3_prepare_v3(
        database,
        (start + offset) as Pointer,
        end - offset,
        0,
        outPointersPointer,
        (outPointersPointer + 8) as Pointer,
      );
      if (status !== SQLITE_OK) throw sqliteError(database);
      const statement = takePointer(0);
      const next = Number(outPointers[1]) - start;
      if (!statement) {
        if (next === offset) break;
        offset = next;
        continue;
      }
      offset = next;
      try {
        if (!hasBound && values !== undefined && values !== null) {
          if (typeof values !== "object") throw new TypeError("Expected bindings to be an object or array");
          bindValues(statement, loadParameterNames(statement), values, internalFlags, () => {
            openPointer(connection, "Database has closed");
          });
          hasBound = true;
        }
        const runStatus = library.sqoolite_run(statement, ranPointer);
        if (runStatus !== SQLITE_DONE) throw sqliteError(database);
      } finally {
        library.sqlite3_finalize(statement);
      }
      changes += Number(ran[0]);
      hasRun = true;
    }
    if (!hasRun) throw new Error("Query contained no valid SQL statement; likely empty query.");
    lastRun.changes = changes;
    lastRun.lastInsertRowid = internalFlags & SAFE_INTEGERS ? ran[1]! : Number(ran[1]);
  },

  close(handle: number, throwOnError: boolean) {
    closeConnection(connections[handle]!, throwOnError);
  },
};
