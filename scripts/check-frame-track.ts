// Which way frames leave and reach a track: Chromium on the main thread, Safari 18 in a worker (GRYT-2431),
// Firefox and Safari 16.4 to 17 through a <video> and a captured <canvas>.

import assert from "node:assert/strict";
import { resolveObjectURL } from "node:buffer";
import vm from "node:vm";

type Mode = { inWorker: boolean } | "throws" | "silent";
// What the probe sends and gets back.
type Message = { data: string | boolean };
type Scope = { onmessage?: (e: Message) => void; postMessage?: (v: string | boolean) => void };
let workers = 0;

// Runs the real worker source in a sandbox that has the worker APIs or doesn't.
function fakeWorker(mode: Mode) {
  return class {
    onmessage: ((e: Message) => void) | null = null;
    onerror: (() => void) | null = null;
    private ready: Promise<Scope>;
    constructor(url: string) {
      workers++;
      const blob = resolveObjectURL(url);
      if (!blob) throw new Error(`no blob at ${url}`);
      this.ready = blob.text().then((source) => {
        const self: Scope = {};
        self.postMessage = (data) => queueMicrotask(() => this.onmessage?.({ data }));
        const api = typeof mode === "object" && mode.inWorker ? { MediaStreamTrackProcessor: class {}, VideoTrackGenerator: class {} } : {};
        vm.runInNewContext(source, { self, ...api });
        return self;
      });
    }
    postMessage(data: string) {
      if (mode === "throws") return void queueMicrotask(() => this.onerror?.());
      if (mode === "silent") return;
      void this.ready.then((self) => self.onmessage?.({ data }));
    }
    terminate() {}
  };
}

class FakeFrame {
  displayWidth = 640;
  displayHeight = 360;
  timestamp: number;
  closed = false;
  constructor(_source: object | null, init?: { timestamp?: number }) {
    this.timestamp = init?.timestamp ?? 0;
  }
  close() {
    this.closed = true;
  }
}

// A page with <video> and a capturable <canvas>, as Firefox has, and what was done to them.
function fakePage(o: { paints: boolean }) {
  const seen = { drawn: [] as FakeFrame[], canvas: { width: 300, height: 150 }, videos: 0, painted: [] as (() => void)[], stopped: false };
  const out = { stop: () => (seen.stopped = true) };
  const video = {
    style: {}, readyState: 4, videoWidth: 640, muted: false, playsInline: false, srcObject: null as object | null,
    play: async () => undefined,
    remove: () => seen.videos--,
    ...(o.paints ? { requestVideoFrameCallback: (cb: () => void) => seen.painted.push(cb) } : {}),
  };
  const canvas = Object.assign(seen.canvas, {
    getContext: () => ({ drawImage: (f: FakeFrame) => seen.drawn.push(f) }),
    captureStream: () => ({ getVideoTracks: () => [out] }),
  });
  class HTMLCanvasElement {
    captureStream() {}
  }
  const document = {
    createElement: (tag: string) => (tag === "canvas" ? canvas : video),
    body: { append: () => seen.videos++ },
  };
  Object.assign(globalThis, { VideoFrame: FakeFrame, HTMLCanvasElement, document, MediaStream: class {} });
  return { seen, out };
}

function fakeTrack() {
  const listeners: (() => void)[] = [];
  return {
    getSettings: () => ({ frameRate: 30 }),
    addEventListener: (_: string, f: () => void) => listeners.push(f),
    removeEventListener: (_: string, f: () => void) => listeners.splice(listeners.indexOf(f), 1),
    end: () => listeners.forEach((f) => f()),
    listeners,
  };
}

const load = () => import(`../dist/transport/frameTrack.js?${Math.random()}`);
const clearPage = () => Object.assign(globalThis, { VideoFrame: undefined, HTMLCanvasElement: undefined, document: undefined, MediaStream: undefined });

async function supported(mode: Mode, main = false): Promise<boolean> {
  const onMain = main ? class {} : undefined;
  Object.assign(globalThis, { Worker: fakeWorker(mode), MediaStreamTrackProcessor: onMain, MediaStreamTrackGenerator: onMain });
  // A fresh copy of the module each time, so its cached answer starts empty.
  const { frameTracksSupported } = await load();
  const first: boolean = await frameTracksSupported();
  const before = workers;
  assert.equal(await frameTracksSupported(), first, "the answer is cached");
  assert.equal(workers, before, "the worker is asked once");
  return first;
}

assert.equal(await supported({ inWorker: true }), true, "Safari 18: both in a worker");
assert.equal(await supported({ inWorker: false }), false, "WebCodecs without a worker processor or a capturable canvas");
assert.equal(await supported("throws"), false, "a worker that fails to load");
assert.equal(await supported("silent"), false, "a worker that never answers");
workers = 0;
assert.equal(await supported("silent", true), true, "Chromium: both on the main thread");
assert.equal(workers, 0, "Chromium starts no worker");
fakePage({ paints: true });
assert.equal(await supported({ inWorker: false }), true, "Firefox: a <video> and a <canvas>");
clearPage();

// Firefox sending: frames come off the video as it reports them painted, stamped strictly increasing.
{
  const { seen } = fakePage({ paints: true });
  const track = fakeTrack();
  const { readFrames } = await load();
  const reader = (readFrames(track) as ReadableStream<FakeFrame>).getReader();
  await new Promise((r) => setTimeout(r, 0));
  assert.equal(seen.videos, 1, "the video is in the page");
  seen.painted.shift()?.();
  const a = (await reader.read()).value;
  seen.painted.shift()?.();
  const b = (await reader.read()).value;
  assert.ok(a && b && b.timestamp > a.timestamp, "timestamps go up");
  assert.equal(seen.painted.length, 1, "the next paint is asked for");
  track.end();
  seen.painted.shift()?.();
  assert.equal((await reader.read()).done, true, "the stream ends with the track");
  assert.equal(seen.videos, 0, "the video is taken out");
  assert.equal(track.listeners.length, 0, "nothing stays listening on the track");
  clearPage();
}

// Without paint callbacks a timer at the track's rate reads the video instead.
{
  fakePage({ paints: false });
  const track = fakeTrack();
  const { readFrames } = await load();
  const reader = (readFrames(track) as ReadableStream<FakeFrame>).getReader();
  const frame = await Promise.race([reader.read(), new Promise<null>((r) => setTimeout(() => r(null), 500))]);
  assert.ok(frame && frame.value instanceof FakeFrame, "a frame arrives on the timer");
  await reader.cancel();
  clearPage();
}

// Firefox receiving: decoded pictures are drawn onto a canvas sized to them, whose capture is the track.
{
  const { seen, out } = fakePage({ paints: true });
  const { writeFrames } = await load();
  const { track, writable } = writeFrames();
  assert.equal(await track, out, "the canvas capture is the track");
  const writer = (writable as WritableStream<FakeFrame>).getWriter();
  const picture = new FakeFrame(null, { timestamp: 1 });
  await writer.write(picture);
  assert.deepEqual([seen.canvas.width, seen.canvas.height], [640, 360], "the canvas takes the picture's size");
  assert.equal(seen.drawn[0], picture, "the picture is drawn");
  assert.ok(picture.closed, "and closed");
  await writer.close();
  assert.ok(seen.stopped, "closing stops the track");
  clearPage();
}

console.log("frame tracks: Chromium needs no worker, Safari 18 uses one, Firefox goes through a video and a canvas");
