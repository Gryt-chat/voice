// Noise reduction (native/denoise) through the mic effects, and the helper linking it. Needs cargo, and on a Mac
// both Rust targets; the first run downloads DeepFilterNet's libDF and model, about 8 MB.
import { execFileSync } from "node:child_process";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

execFileSync("node", ["native/tools/build-helper.mjs"], { stdio: "inherit", env: { ...process.env, GRYT_VOICE_DENOISE: "1" } });
const lib = process.platform === "darwin" ? "native/build/denoise-target/libgryt_denoise.a" : "native/build/denoise-target/release/libgryt_denoise.a";
const libs = process.platform === "darwin" ? ["-framework", "CoreFoundation", "-framework", "Security"] : ["-lpthread", "-ldl"];
const bin = join(mkdtempSync(join(tmpdir(), "gv-denoise-")), "denoise_test");
execFileSync("cc", [
  "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DGV_DENOISE", "-o", bin,
  "native/core/effects.c", "native/test/denoise_test.c", lib, "-lm", ...libs,
]);
console.log(execFileSync(bin, ["native/build/dfn-src/models/DeepFilterNet3_onnx.tar.gz"], { encoding: "utf8" }).trim());
