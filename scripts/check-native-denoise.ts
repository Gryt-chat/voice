// Noise reduction (native/denoise) through the mic effects, and the helper loading it. Needs cargo, and on a Mac
// both Rust targets; the first run downloads DeepFilterNet's libDF and model, about 8 MB.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const dir = mkdtempSync(join(tmpdir(), "gv-denoise-"));
// A space in the path, as in macOS's Application Support.
const lib = join(dir, "noise library");
execFileSync("node", ["native/tools/build-denoise.mts", lib], { stdio: "inherit" });
const model = "native/build/dfn-src/models/DeepFilterNet3_onnx.tar.gz";
const test = join(dir, "denoise_test");
execFileSync("cc", [
  "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DGV_DENOISE", "-o", test,
  "native/core/effects.c", "native/tools/denoise_library.c", "native/test/denoise_test.c", "-lm", "-ldl",
]);
console.log(execFileSync(test, [lib, model], { encoding: "utf8" }).trim());

const helper = join(dir, "gryt-voice");
execFileSync("node", ["native/tools/build-helper.mjs", helper], { stdio: "inherit" });
assert.ok(!readFileSync(helper).includes("panicked at"), "the helper carries the noise reduction's code");
const said = execFileSync(helper, { input: `denoise 1 ${model}\ndenoiser ${dir}/missing\ndenoiser ${lib}\ndenoise 0\ndenoise 1 ${model}\nquit\n`, encoding: "utf8", timeout: 60_000 });
assert.deepEqual(said.trim().split("\n"), ["denoiser 0", "denoiser 1"]);
console.log("noise reduction ok: the helper has none of its code, loads it when told, and goes on without it");
