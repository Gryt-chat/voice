// Builds gryt-voice (native/tools/voice_helper.c) for this machine, for the desktop app (GRYT-1837).
// Plain JS so it runs from node_modules. Usage: node native/tools/build-helper.mjs [out file] [cc]
// Noise reduction is a library of its own, built by build-denoise.mjs and handed over with the denoiser command.
import { execFileSync } from "node:child_process";
import { existsSync, mkdirSync, readdirSync } from "node:fs";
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

// 13.0 is the app's floor.
if (process.platform === "darwin") process.env.MACOSX_DEPLOYMENT_TARGET ??= "13.0";
mkdirSync(dirname(out), { recursive: true });
execFileSync(cc, [
  ...arch,
  "-std=c11", "-O2", "-DGV_DENOISE", "-DOPUS_BUILD=1", "-DUSE_ALLOCA=1", "-DHAVE_LRINTF=1", "-DHAVE_LRINT=1",
  ...(process.platform === "win32" ? [] : ["-D_DEFAULT_SOURCE"]),
  ...["include", "celt", "silk", "silk/float", "."].map((d) => `-I${join(opus, d)}`),
  "-o", out,
  join(root, "native/tools/voice_helper.c"), join(root, "native/tools/share_capture.c"), join(root, "native/tools/denoise_library.c"), ...core, join(root, device), join(root, "codec/opus/shim.c"),
  join(root, "native/vendor/monocypher/monocypher.c"), ...opusFiles, ...platform, ...libs,
], { cwd: root, stdio: "inherit" });
console.log(out);
