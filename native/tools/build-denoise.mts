// Builds the noise reduction (native/denoise, DeepFilterNet) as the library gryt-voice loads. Needs cargo, and on a Mac
// the Rust targets of the archs in GRYT_VOICE_ARCH, both by default. Usage: node native/tools/build-denoise.mts [out file]
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { copyFileSync, existsSync, mkdirSync, readFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const build = join(root, "native/build");
const name = ({ darwin: "libgryt_denoise.dylib", win32: "gryt_denoise.dll" } as Record<string, string>)[process.platform] ?? "libgryt_denoise.so";
const out = resolve(process.argv[2] ?? join(build, name));
const mac = process.platform === "darwin";

const commit = "7b14b895fe7fc42cab72b4a4c1e49c982bd6404b";
const sha = "3b0ed32f3d5d9c941497c2525819680b52ec6b7af8cd7e7c830a65bce783560b";
const src = join(build, "dfn-src");
if (!existsSync(join(src, "libDF"))) {
  const tgz = join(build, "dfn.tar.gz");
  mkdirSync(src, { recursive: true });
  execFileSync("curl", ["-sSfL", "-o", tgz, `https://github.com/Gryt-chat/voice/releases/download/deps-deepfilternet-7b14b895/deepfilternet-${commit.slice(0, 12)}-libdf-dfn3.tar.gz`], { stdio: "inherit" });
  if (createHash("sha256").update(readFileSync(tgz)).digest("hex") !== sha) throw new Error("DeepFilterNet tarball sha256 mismatch");
  // Relative paths: Git Bash's tar reads "C:" in an absolute path as a remote host.
  execFileSync("tar", ["xzf", "dfn.tar.gz", "-C", "dfn-src", "--strip-components=1",
    `DeepFilterNet-${commit}/libDF`, `DeepFilterNet-${commit}/models/DeepFilterNet3_onnx.tar.gz`], { cwd: build });
}

// Windows: the C runtime goes inside, since a computer doesn't have to have it. Mac: no build path in the library's own name.
const flags = ({ win32: "-Ctarget-feature=+crt-static", darwin: `-Clink-arg=-Wl,-install_name,@rpath/${name}` } as Record<string, string>)[process.platform];
// 13.0 is the app's floor.
if (mac) process.env.MACOSX_DEPLOYMENT_TARGET ??= "13.0";
const target = join(build, "denoise-target");
const triples = mac ? (process.env.GRYT_VOICE_ARCH ?? "arm64 x86_64").split(" ").map((a) => `${a === "arm64" ? "aarch64" : a}-apple-darwin`) : [null];
const built = triples.map((t) => {
  execFileSync("cargo", ["build", "--release", "--locked", "--manifest-path", join(root, "native/denoise/Cargo.toml"), ...(t ? ["--target", t] : [])],
    { cwd: root, stdio: "inherit", env: { ...process.env, CARGO_TARGET_DIR: target, ...(flags && { RUSTFLAGS: flags }) } });
  return join(target, t ?? "", "release", name);
});
mkdirSync(dirname(out), { recursive: true });
if (mac) execFileSync("lipo", ["-create", "-output", out, ...built]);
else copyFileSync(built[0], out);
console.log(out);
