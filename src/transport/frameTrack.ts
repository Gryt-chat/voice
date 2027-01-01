/** Frames out of a MediaStreamTrack and into a new one: on Chromium's main thread, through a worker on Safari 18
    (GRYT-2431), and elsewhere, Firefox say, off a <video> playing the track and onto a captured <canvas>. */

const onMainThread = () => typeof MediaStreamTrackProcessor === "function" && typeof MediaStreamTrackGenerator === "function";

const onElements = () =>
  typeof VideoFrame === "function" && typeof document !== "undefined" && typeof HTMLCanvasElement === "function" &&
  typeof HTMLCanvasElement.prototype.captureStream === "function";

// Runs in the worker, from its source text, so it may use nothing from this module.
function workerMain() {
  self.onmessage = ({ data }) => {
    if (data === "probe") return self.postMessage(typeof MediaStreamTrackProcessor === "function" && typeof VideoTrackGenerator === "function");
    if (data === "generate") {
      const generator = new VideoTrackGenerator();
      const writer = generator.writable.getWriter();
      self.postMessage(generator.track, { transfer: [generator.track] });
      self.onmessage = ({ data: frame }: MessageEvent<VideoFrame | null>) => {
        if (!frame) return (generator.track.stop(), self.close());
        // A track nobody reads backs up; the newest picture matters, not the queue.
        if ((writer.desiredSize ?? 1) <= 0) return frame.close();
        void writer.write(frame).catch(() => frame.close());
      };
      return;
    }
    const track = data as MediaStreamTrack;
    const reader = new MediaStreamTrackProcessor({ track }).readable.getReader();
    self.onmessage = () => (void reader.cancel().catch(() => undefined), track.stop(), self.close());
    let last = -1;
    void (async () => {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) return self.postMessage(null);
        // WebKit stamps a canvas capture's frames all 0, and the encoder and our stats key on the timestamp.
        const frame = value.timestamp > last ? value : new VideoFrame(value, { timestamp: Math.max(last + 1, Math.round(performance.now() * 1000)) });
        if (frame !== value) value.close();
        last = frame.timestamp;
        self.postMessage(frame, { transfer: [frame] });
      }
    })().catch(() => self.postMessage(null));
  };
}

const startWorker = () =>
  new Worker(URL.createObjectURL(new Blob([`(${String(workerMain)})()`], { type: "text/javascript" })));

let probed: Promise<boolean> | undefined;

/** Whether a worker has the processor and generator, asked once. */
function inWorker(): Promise<boolean> {
  if (typeof Worker !== "function") return Promise.resolve(false);
  probed ??= new Promise<boolean>((resolve) => {
    const worker = startWorker();
    const done = (ok: boolean) => (clearTimeout(timer), worker.terminate(), resolve(ok));
    // A worker that never answers, a blocked blob: URL say, counts as no.
    const timer = setTimeout(() => done(false), 2000);
    worker.onmessage = ({ data }: MessageEvent<boolean>) => done(data === true);
    worker.onerror = () => done(false);
    worker.postMessage("probe");
  });
  return probed;
}

/** Whether this browser can read frames from a track and make a track from frames, one way or another. */
export async function frameTracksSupported(): Promise<boolean> {
  return onMainThread() || (await inWorker()) || onElements();
}

type Source = ReadableStreamDefaultController<VideoFrame>;

/** Pushes the track's frames into `c` and returns what stops it. A clone goes, so `track` keeps playing where it's shown. */
function workerFrames(track: MediaStreamTrack, c: Source): () => void {
  const worker = startWorker();
  let cancelled = false;
  worker.onmessage = ({ data }: MessageEvent<VideoFrame | null>) => {
    if (cancelled) return data?.close();
    if (!data) return (c.close(), worker.terminate());
    // Two waiting is enough; past that the reader is behind and older frames go.
    if ((c.desiredSize ?? 1) <= 0) return data.close();
    c.enqueue(data);
  };
  worker.onerror = () => c.error(new Error("this browser can't read frames from a track"));
  const clone = track.clone();
  worker.postMessage(clone, [clone]);
  return () => {
    cancelled = true;
    worker.postMessage("stop");
  };
}

function elementFrames(track: MediaStreamTrack, c: Source): () => void {
  const video = document.createElement("video");
  video.muted = true;
  video.playsInline = true;
  // In the page rather than detached: a video that isn't laid out may never be painted or report its frames.
  video.style.cssText = "position:fixed;left:0;top:0;width:1px;height:1px;opacity:0;pointer-events:none";
  video.srcObject = new MediaStream([track]);
  document.body.append(video);
  void video.play().catch(() => undefined);
  let live = true;
  let last = -1;
  let painted = 0;
  const grab = () => {
    if (!live || video.readyState < 2 || !video.videoWidth || (c.desiredSize ?? 1) <= 0) return;
    last = Math.max(last + 1, Math.round(performance.now() * 1000));
    try {
      c.enqueue(new VideoFrame(video, { timestamp: last }));
    } catch {
      // No picture yet.
    }
  };
  const onPainted = () => {
    if (!live) return;
    painted = performance.now();
    grab();
    video.requestVideoFrameCallback(onPainted);
  };
  if (typeof video.requestVideoFrameCallback === "function") video.requestVideoFrameCallback(onPainted);
  // Where frames aren't reported, or stop being, a timer at the track's rate takes over.
  const timer = setInterval(() => performance.now() - painted > 250 && grab(), 1000 / Math.min(60, track.getSettings().frameRate || 30));
  const stop = () => {
    live = false;
    clearInterval(timer);
    track.removeEventListener("ended", ended);
    video.srcObject = null;
    video.remove();
  };
  const ended = () => (stop(), c.close());
  track.addEventListener("ended", ended);
  return stop;
}

/** The track's frames. */
export function readFrames(track: MediaStreamTrack): ReadableStream<VideoFrame> {
  if (onMainThread()) return new MediaStreamTrackProcessor({ track }).readable;
  let stop: (() => void) | null = null;
  let cancelled = false;
  return new ReadableStream<VideoFrame>({
    async start(c) {
      const worker = await inWorker();
      if (cancelled) return;
      if (!worker && !onElements()) throw new Error("this browser can't read frames from a track");
      stop = (worker ? workerFrames : elementFrames)(track, c);
    },
    cancel() {
      cancelled = true;
      stop?.();
    },
  }, { highWaterMark: 2 });
}

interface Sink {
  track: Promise<MediaStreamTrack>;
  write(frame: VideoFrame): void;
  close(): void;
}

function workerSink(): Sink {
  const worker = startWorker();
  const track = new Promise<MediaStreamTrack>((resolve, reject) => {
    worker.onmessage = ({ data }: MessageEvent<MediaStreamTrack>) => resolve(data);
    worker.onerror = () => reject(new Error("this browser can't make a track from frames"));
  });
  worker.postMessage("generate");
  return { track, write: (frame) => worker.postMessage(frame, [frame]), close: () => worker.postMessage(null) };
}

function canvasSink(): Sink {
  const canvas = document.createElement("canvas");
  // Firefox won't capture a canvas that has no context yet.
  const ctx = canvas.getContext("2d", { alpha: false });
  const track = canvas.captureStream().getVideoTracks()[0];
  return {
    track: track ? Promise.resolve(track) : Promise.reject(new Error("this browser can't make a track from frames")),
    write(frame) {
      if (canvas.width !== frame.displayWidth) canvas.width = frame.displayWidth;
      if (canvas.height !== frame.displayHeight) canvas.height = frame.displayHeight;
      ctx?.drawImage(frame, 0, 0, canvas.width, canvas.height);
      frame.close();
    },
    close: () => track?.stop(),
  };
}

/** A video track drawing what's written to `writable`. Off Chromium the track waits on the worker probe, hence the promise. */
export function writeFrames(): { track: Promise<MediaStreamTrack>; writable: WritableStream<VideoFrame> } {
  if (onMainThread()) {
    const generator = new MediaStreamTrackGenerator({ kind: "video" });
    return { track: Promise.resolve(generator), writable: generator.writable };
  }
  const sink = inWorker().then((worker) => (worker ? workerSink() : canvasSink()));
  return {
    track: sink.then((s) => s.track),
    writable: new WritableStream<VideoFrame>({
      write: async (frame) => (await sink).write(frame),
      close: async () => (await sink).close(),
    }),
  };
}
