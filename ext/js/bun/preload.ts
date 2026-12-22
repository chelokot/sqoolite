import { plugin } from "bun";

if (process.platform === "darwin" && process.arch === "arm64") {
  console.warn("sqoolite: Bun crashes when it uses the library on Apple Silicon. Using the built-in SQLite instead.");
} else {
  plugin({
    name: "sqoolite",
    setup(build) {
      build.onResolve({ filter: /^sqlite$/, namespace: "bun" }, () => ({ path: `${import.meta.dir}/sqlite.ts` }));
    },
  });
}
