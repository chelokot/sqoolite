import { plugin } from "bun";

plugin({
  name: "sqoolite",
  setup(build) {
    build.onResolve({ filter: /^sqlite$/, namespace: "bun" }, () => ({ path: `${import.meta.dir}/sqlite.ts` }));
  },
});
