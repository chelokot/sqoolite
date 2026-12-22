#!/usr/bin/env node
const { existsSync } = require("node:fs");

const musl = process.platform === "linux" && !process.report.getReport().header.glibcVersionRuntime;
const file = process.platform === "darwin"
  ? "darwin.dylib"
  : `${process.platform}-${process.arch}${musl ? "-musl" : ""}.so`;
const path = `${__dirname}/lib/${file}`;

if (!existsSync(path)) {
  throw new Error(`sqoolite does not include ${file}`);
}

module.exports = path;

if (require.main === module) {
  console.log(path);
}
