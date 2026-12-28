// Builds gryt-voice (native/tools/voice_helper.c) for this machine, for the desktop app (GRYT-1837).
// Plain JS so it runs from node_modules. Usage: node native/tools/build-helper.mjs [out file] [cc]
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, readdirSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const out = resolve(process.argv[2] ?? join(root, "native/build", process.platform === "win32" ? "gryt-voice.exe" : "gryt-voice"));
const cc = process.argv[3] ?? process.env.CC ?? "cc";
const opus = join(root, "native/build/opus-src");
if (!existsSync(opus)) execFileSync("sh", ["native/opus/source.sh"], { cwd: root, stdio: "inherit" });

// libopus from its source, as the podspec builds it, so no configure step runs on any OS.
const opusFiles = ["celt", "silk", "silk/float", "src"].flatMap((dir) =>
  readdirSync(join(opus, dir))
    .filter((f) => f.endsWith(".c") && !/^(opus_demo|opus_compare|repacketizer_demo|opus_custom_demo)\.c$/.test(f))
    .map((f) => join(opus, dir, f)),
);
const core = ["voice", "net", "ws", "tls", "tls_apple", "tls_schannel", "seal", "engine", "effects", "jitter", "packet"].map((f) => join(root, `native/core/${f}.c`));
// macOS picks per output: the voice unit on built-in speakers, miniaudio elsewhere. Other OSes: miniaudio.
const device = process.platform === "darwin" ? "native/core/device_mac.c" : "native/core/device.c";
const libs = {
  darwin: ["-framework", "AudioToolbox", "-framework", "CoreAudio", "-framework", "CoreFoundation", "-framework", "Network", "-framework", "Security", "-lobjc"],
  linux: ["-lpthread", "-ldl"],
  win32: ["-lws2_32", "-lole32", "-lwinmm", "-lsecur32"],
}[process.platform] ?? [];

// The MSVC runtime has no separate libm, and -lm there is a hard link error
// rather than a no-op. The deprecation warnings are the CRT's opinion of
// strtok and snprintf, which this code uses on purpose.
const platform = process.platform === "win32"
  ? ["-D_CRT_SECURE_NO_WARNINGS"]
  : ["-lm"];

// One universal Mac binary, so a build on either arch serves both. GRYT_VOICE_ARCH=arm64 builds only that one.
const archs = process.platform === "darwin" ? (process.env.GRYT_VOICE_ARCH ?? "arm64 x86_64").split(" ") : [];
const arch = archs.flatMap((a) => ["-arch", a]);

// GRYT_VOICE_DENOISE=1 adds DeepFilterNet (native/denoise), which needs cargo, and on a Mac the Rust targets of the archs it builds.
// The model isn't built in: the app hands over its path with the denoise command.
const denoise = process.env.GRYT_VOICE_DENOISE === "1" ? ["-DGV_DENOISE", buildDenoise(), ...denoiseLibs()] : [];

// The Rust std libs the staticlib needs on Windows, from `rustc --print native-static-libs`.
function denoiseLibs() {
  return process.platform === "win32" ? ["-lbcrypt", "-ladvapi32", "-lntdll", "-luserenv", "-ldbghelp", "-lsynchronization"] : [];
}

function buildDenoise() {
  // The Rust objects and the helper link have to agree on it, or ld warns for every tract object. 13.0 is the app's floor.
  if (process.platform === "darwin") process.env.MACOSX_DEPLOYMENT_TARGET ??= "13.0";
  const commit = "7b14b895fe7fc42cab72b4a4c1e49c982bd6404b";
  const sha = "3b0ed32f3d5d9c941497c2525819680b52ec6b7af8cd7e7c830a65bce783560b";
  const src = join(dirname(opus), "dfn-src");
  if (!existsSync(join(src, "libDF"))) {
    const tgz = join(dirname(opus), "dfn.tar.gz");
    mkdirSync(src, { recursive: true });
    execFileSync("curl", ["-sSfL", "-o", tgz, `https://github.com/Gryt-chat/voice/releases/download/deps-deepfilternet-7b14b895/deepfilternet-${commit.slice(0, 12)}-libdf-dfn3.tar.gz`], { stdio: "inherit" });
    if (createHash("sha256").update(readFileSync(tgz)).digest("hex") !== sha) throw new Error("DeepFilterNet tarball sha256 mismatch");
    // Relative paths: Git Bash's tar reads "C:" in an absolute path as a remote host.
    execFileSync("tar", ["xzf", "dfn.tar.gz", "-C", "dfn-src", "--strip-components=1",
      `DeepFilterNet-${commit}/libDF`, `DeepFilterNet-${commit}/models/DeepFilterNet3_onnx.tar.gz`], { cwd: dirname(opus) });
  }
  const target = join(dirname(opus), "denoise-target");
  const triples = process.platform === "darwin" ? archs.map((a) => `${a === "arm64" ? "aarch64" : a}-apple-darwin`) : [null];
  const built = triples.map((t) => {
    execFileSync("cargo", ["build", "--release", "--locked", "--manifest-path", join(root, "native/denoise/Cargo.toml"), ...(t ? ["--target", t] : [])],
      { cwd: root, stdio: "inherit", env: { ...process.env, CARGO_TARGET_DIR: target } });
    return join(target, t ?? "", "release", process.platform === "win32" ? "gryt_denoise.lib" : "libgryt_denoise.a");
  });
  if (process.platform !== "darwin") return built[0];
  const lib = join(target, "libgryt_denoise.a");
  execFileSync("lipo", ["-create", "-output", lib, ...built]);
  return lib;
}

mkdirSync(dirname(out), { recursive: true });
execFileSync(cc, [
  ...arch,
  "-std=c11", "-O2", "-DOPUS_BUILD=1", "-DUSE_ALLOCA=1", "-DHAVE_LRINTF=1", "-DHAVE_LRINT=1",
  ...(process.platform === "win32" ? [] : ["-D_DEFAULT_SOURCE"]),
  ...["include", "celt", "silk", "silk/float", "."].map((d) => `-I${join(opus, d)}`),
  "-o", out,
  join(root, "native/tools/voice_helper.c"), join(root, "native/tools/share_capture.c"), ...core, join(root, device), join(root, "codec/opus/shim.c"),
  join(root, "native/vendor/monocypher/monocypher.c"), ...opusFiles, ...denoise, ...platform, ...libs,
], { cwd: root, stdio: "inherit" });
console.log(out);
