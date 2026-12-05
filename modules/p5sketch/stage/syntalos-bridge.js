/*
 * Connects a p5.js sketch to Syntalos. Loaded before the sketch, it provides the
 * global `syntalos` object that is described in the module documentation.
 */
(function () {
  'use strict';

  // frame message header, see framesocket-proto.h
  const HEADER_SIZE = 36;
  const MAGIC = 0x35503553;
  const MSG_TO_PAGE = 1;
  const MSG_FROM_PAGE = 2;

  // revision of the sketch this page shows, the module worker ignores reports from older pages
  const REVISION = Number(new URLSearchParams(location.search).get('rev'));

  let bridge = null;        // the module worker's StageBridge, once the channel is up
  let frameWorker = null;   // a Web Worker with the connection that carries the pixels
  let canSendFrame = false; // the connection is open and the previous frame has left
  let sketch = null;        // the p5 instance
  let ports = [];
  let options = {};
  let running = false;      // a run is active
  let setupDone = false;    // setup() of the sketch has finished
  let started = false;      // the onStart() handlers were called for this run, so data is passed on
  // QWebChannel sends property changes like 'running' on a timer, but plain signals like
  // dataReceived and the frame socket deliver at once. So the first data and frames of a run
  // can arrive before runningChanged, and wait here (and in arrivedFrames) until then.
  let earlyData = [];       // [port ID, value]
  let failed = false;       // the sketch has reported an error
  let clockAnchor = null;   // { masterUsec, localMsec }: what the master clock showed at a local time

  const dataHandlers = new Map();   // port ID -> [function]
  const frameHandlers = new Map();
  const startHandlers = [];
  const stopHandlers = [];
  const arrivedFrames = new Map();  // port ID -> { pixels, meta }, waiting for the next animation frame
  const latestFrames = new Map();   // port ID -> { image, meta }

  let nextCaptureMsec = 0;
  let captureCanvas = null;
  let reportedCanvasSize = '';

  // ---- errors and console -------------------------------------------------

  // line of the sketch a call stack leads to, or 0
  function sketchLine(stack) {
    const match = /sketch\.js[^:]*:(\d+)/.exec(stack ?? '');
    return match ? Number(match[1]) : 0;
  }

  function reportError(error, line = 0) {
    failed = true;
    bridge?.sketchError(REVISION, error?.message ?? String(error), line || sketchLine(error?.stack));
  }

  // Both listeners keep the browser from printing the error as well, we have reported it already.
  window.addEventListener('error', (ev) => {
    // a syntax error has no call stack, the event is the only place that knows its line
    reportError(ev.error ?? ev.message, ev.filename?.includes('sketch.js') ? ev.lineno : 0);
    ev.preventDefault();
  });
  window.addEventListener('unhandledrejection', (ev) => {
    reportError(ev.reason);
    ev.preventDefault();
  });

  // Report a wrong use of the syntalos API. The Error is created here, so its call
  // stack has the line of the sketch that called us.
  function usageError(message) {
    reportError(new Error(message));
  }

  // The Studio console shows text, so objects are printed as JSON and not as "[object Object]".
  function formatValue(value) {
    if (typeof value !== 'object' || value === null || value instanceof Error) return String(value);
    if (!Array.isArray(value) && value.toString !== Object.prototype.toString) return String(value);
    try { return JSON.stringify(value); } catch { return String(value); }
  }

  function logToStudio(level, args) {
    bridge.log(level, args.map(formatValue).join(' '), sketchLine(new Error().stack));
  }

  // Forward console output to the Studio, with the line of the sketch that printed it.
  // p5's print() ends up here as well.
  const CONSOLE_LEVELS = { log: 'info', info: 'info', debug: 'info', warn: 'warning', error: 'error' };
  for (const [method, level] of Object.entries(CONSOLE_LEVELS)) {
    const original = console[method].bind(console);
    console[method] = (...args) => {
      if (bridge) logToStudio(level, args);
      else original(...args);
    };
  }

  function callHandlers(handlers, ...args) {
    for (const handler of handlers ?? []) {
      try { handler(...args); } catch (e) { reportError(e); }
    }
  }

  // ---- master clock -------------------------------------------------------

  // Time since the run started in microseconds like all times of Syntalos, or -1 outside
  // of a run. This is estimated from a master clock reading that is refreshed once a
  // second, so it is only good to about a millisecond.
  function timeUsec() {
    if (!running || !clockAnchor) return -1;
    return Math.round(clockAnchor.masterUsec + (performance.now() - clockAnchor.localMsec) * 1000);
  }

  function setClockAnchor(anchor) {
    if (typeof anchor?.masterUsec !== 'number') return;
    // the reading is a bit old when it arrives, sentMsec (wall clock) tells us by how much
    const ageMsec = Math.min(Math.max(Date.now() - anchor.sentMsec, 0), 1000);
    clockAnchor = { masterUsec: anchor.masterUsec, localMsec: performance.now() - ageMsec };
  }

  // ---- ports --------------------------------------------------------------

  // a port for video frames if isFrame is true, one for other data if it is false, any port if it is not given
  function findPort(id, direction, isFrame) {
    return ports.find(
      (p) => p.id === id && p.direction === direction && (isFrame === undefined || (p.type === 'Frame') === isFrame));
  }

  // Metadata of an input port as announced by its source, e.g. the column names of a table.
  // It is only available once a run has started.
  function metadata(portId) {
    if (!findPort(portId, 'in')) usageError(`syntalos.metadata(): '${portId}' is not an input port.`);
    return structuredClone(bridge?.inputMetadata[portId] ?? {});
  }

  function addHandler(handlers, what, portId, isFrame, handler) {
    if (typeof handler !== 'function') {
      usageError(`syntalos.${what}(): the second argument has to be a function.`);
    } else if (!findPort(portId, 'in', isFrame)) {
      const kind = isFrame ? 'a Frame input port' : 'an input port for data';
      usageError(`syntalos.${what}(): '${portId}' is not ${kind}. Ports are set up in the Studio.`);
    } else {
      if (!handlers.has(portId)) handlers.set(portId, []);
      handlers.get(portId).push(handler);
    }
  }

  // ---- frames -------------------------------------------------------------

  function connectSocket(url) {
    if (!url) return;
    frameWorker = new Worker('frame-socket.js');
    frameWorker.onmessage = ({ data }) => {
      if (data instanceof ArrayBuffer) onFrameMessage(data);
      else if (data === 'error') console.error('The connection for video frames could not be established.');
      else canSendFrame = true; // 'open' or 'sent'
    };
    frameWorker.postMessage(url);
  }

  function onFrameMessage(buffer) {
    if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < HEADER_SIZE) return;
    const header = new DataView(buffer);
    if (header.getUint32(0, true) !== MAGIC || header.getUint16(4, true) !== MSG_TO_PAGE) return;
    const port = ports[header.getUint16(6, true)];
    const width = header.getUint32(24, true);
    const height = header.getUint32(28, true);
    if (!port || buffer.byteLength !== HEADER_SIZE + width * height * 4) return;

    // Only the latest frame of a port is of interest, it is handed out with the next animation frame.
    // While arrivedFrames has frames, a delivery is pending: an animation frame, or beginRun()
    // if we wait for onStart() to be called.
    if (arrivedFrames.size === 0) requestAnimationFrame(deliverFrames);
    arrivedFrames.set(port.id, {
      pixels: new ImageData(new Uint8ClampedArray(buffer, HEADER_SIZE), width, height),
      meta: {
        index: Number(header.getBigUint64(8, true)),
        timeUsec: Number(header.getBigInt64(16, true)),
        width,
        height,
      },
    });
  }

  // Sketches often read the pixels of a frame, so the canvas of the image is created with
  // willReadFrequently. Without it, reading is slow and the browser warns in the console.
  function createFrameImage(width, height) {
    const image = sketch.createImage(width, height);
    image.canvas = document.createElement('canvas');
    image.canvas.width = width;
    image.canvas.height = height;
    image.drawingContext = image.canvas.getContext('2d', { willReadFrequently: true });
    return image;
  }

  function deliverFrames() {
    // just like data, frames may arrive before onStart() was called, keep them until then
    if (!started) return;

    const frames = [...arrivedFrames];
    arrivedFrames.clear();
    if (!sketch) return; // nobody to give them to, e.g. while the sketch has a syntax error

    for (const [portId, { pixels, meta }] of frames) {
      // keep drawing into the same p5.Image as long as the size stays the same
      let image = latestFrames.get(portId)?.image;
      if (image?.width !== pixels.width || image?.height !== pixels.height)
        image = createFrameImage(pixels.width, pixels.height);
      image.drawingContext.putImageData(pixels, 0, 0);
      image.setModified(true);

      latestFrames.set(portId, { image, meta });
      callHandlers(frameHandlers.get(portId), image, meta);
    }
  }

  // canvas element of what the sketch wants to send, the main canvas by default
  function canvasOf(source) {
    if (!source) return sketch?.canvas;
    if (source instanceof HTMLCanvasElement) return source;
    return source.canvas ?? source.elt; // p5.Graphics, p5.Image or p5.Element
  }

  function sendCanvas(portId, source) {
    const port = findPort(portId, 'out', true);
    if (!port) {
      usageError(`syntalos.sendCanvas(): '${portId}' is not a Frame output port.`);
      return false;
    }
    // skip this frame while the Web Worker is still sending the previous one
    if (!canSendFrame) return false;

    const canvas = canvasOf(source);
    const width = canvas?.width;
    const height = canvas?.height;
    if (!width || !height) return false;

    // Draw on a black 2D canvas first: video has no transparency, and black is what the
    // Stage shows. This also lets us read the pixels of a WebGL canvas.
    captureCanvas ??= document.createElement('canvas');
    if (captureCanvas.width !== width || captureCanvas.height !== height) {
      captureCanvas.width = width;
      captureCanvas.height = height;
    }
    const ctx = captureCanvas.getContext('2d', { willReadFrequently: true });
    ctx.fillStyle = '#000';
    ctx.fillRect(0, 0, width, height);
    ctx.drawImage(canvas, 0, 0);
    const pixels = ctx.getImageData(0, 0, width, height).data;

    // the module worker numbers and timestamps the frame when it arrives
    const message = new Uint8Array(HEADER_SIZE + pixels.byteLength);
    const header = new DataView(message.buffer);
    header.setUint32(0, MAGIC, true);
    header.setUint16(4, MSG_FROM_PAGE, true);
    header.setUint16(6, ports.indexOf(port), true);
    header.setUint32(24, width, true);
    header.setUint32(28, height, true);
    header.setUint32(32, 4, true);
    message.set(pixels, HEADER_SIZE);
    canSendFrame = false;
    frameWorker.postMessage(message.buffer, [message.buffer]);
    return true;
  }

  function captureIfDue() {
    // the options can be changed during a run, a port that was deselected is not an error of the sketch
    if (!options.capture_enabled || !running || !findPort(options.capture_port, 'out', true)) return;

    // The canvas is drawn at the rate of the screen, which is rarely a multiple of the capture
    // rate. The next capture is scheduled from when this one was due, to keep the average rate.
    // If we are more than one interval late, start over to not send missed frames in a burst.
    const now = performance.now();
    if (now < nextCaptureMsec) return;
    const intervalMsec = 1000 / options.capture_fps;
    nextCaptureMsec = now - nextCaptureMsec > intervalMsec ? now + intervalMsec : nextCaptureMsec + intervalMsec;
    sendCanvas(options.capture_port);
  }

  // ---- data ---------------------------------------------------------------

  // position (from 1) of a NaN or Infinity in a table row, which JSON would turn into null on its way
  function nonFiniteCell(value) {
    const cells = Array.isArray(value) ? value : [value];
    return cells.findIndex((cell) => typeof cell === 'number' && !Number.isFinite(cell)) + 1;
  }

  // with {time: true}, a table row gets the time of the master clock as its first cell
  function send(portId, value, { time = false } = {}) {
    const port = findPort(portId, 'out');
    let badCell = 0;
    if (!port)
      usageError(`syntalos.send(): '${portId}' is not an output port. Ports are set up in the Studio.`);
    else if (port.type === 'Frame')
      usageError(`syntalos.send(): '${portId}' is for video frames, they are sent with syntalos.sendCanvas().`);
    else if (time && port.type !== 'TableRow')
      usageError(`syntalos.send(): only table rows can get the time added, '${portId}' is for ${port.type} data.`);
    else if (port.type === 'TableRow' && (badCell = nonFiniteCell(value)))
      usageError(`syntalos.send() to '${portId}': cell ${badCell} is not a finite number.`);
    else
      bridge?.send(portId, value, time);
  }

  function isTableOutput(portId) {
    return findPort(portId, 'out')?.type === 'TableRow';
  }

  // short for a table row with the time, a name and whatever else is given
  function event(portId, name, ...values) {
    if (isTableOutput(portId)) send(portId, [name, ...values], { time: true });
    else usageError(`syntalos.event(): '${portId}' is not an output port for table rows. `
      + "The port comes first, like syntalos.event('events', 'lick', 3).");
  }

  // the column names of a table output, for whatever receives or records its rows
  function setColumns(portId, names) {
    if (!Array.isArray(names)) usageError('syntalos.setColumns(): the column names have to be an array.');
    else if (isTableOutput(portId)) bridge?.setColumns(REVISION, portId, names.map(String));
    else usageError(`syntalos.setColumns(): '${portId}' is not an output port for table rows.`);
  }

  // ---- stage --------------------------------------------------------------

  // With "scale to fit", the canvas fills the window, keeping its aspect ratio. Only the
  // CSS size changes, the sketch and the recording keep the full resolution.
  function fitCanvas() {
    const canvas = sketch?.canvas;
    if (!canvas) return;
    if (options.scale_to_fit) {
      const scale = Math.min(window.innerWidth / sketch.width, window.innerHeight / sketch.height);
      canvas.style.width = `${sketch.width * scale}px`;
      canvas.style.height = `${sketch.height * scale}px`;
    } else {
      canvas.style.width = `${sketch.width}px`;
      canvas.style.height = `${sketch.height}px`;
    }
  }
  window.addEventListener('resize', fitCanvas);

  // canvas size in units of the sketch and in device pixels, which differ on HiDPI screens
  function canvasSize() {
    return sketch?.canvas ? [sketch.width, sketch.height, sketch.canvas.width, sketch.canvas.height] : [0, 0, 0, 0];
  }

  function onSetupDone() {
    setupDone = true;
    reportedCanvasSize = canvasSize().join('x');
    fitCanvas();
    bridge?.sketchReady(REVISION, ...canvasSize());
    // a sketch that is loaded during a run would never see it start otherwise
    beginRun();
  }

  // Call the onStart() handlers once per run, after setup() and before any data or frames,
  // then pass on what has arrived in the meantime.
  function beginRun() {
    if (started || !running || !setupDone) return;
    started = true;
    callHandlers(startHandlers);
    for (const [portId, value] of earlyData.splice(0))
      callHandlers(dataHandlers.get(portId), value);
    deliverFrames();
  }

  function endRun() {
    if (started) callHandlers(stopHandlers);
    started = false;
    earlyData.length = 0;
    arrivedFrames.clear();
  }

  function onDrawDone() {
    const size = canvasSize().join('x');
    if (size !== reportedCanvasSize) {
      reportedCanvasSize = size;
      fitCanvas();
      bridge?.canvasResized(REVISION, ...canvasSize());
    }
    captureIfDue();
  }

  function startSketch() {
    if (!window.p5) {
      reportError('p5.js could not be loaded.');
      return;
    }
    p5.registerAddon((p5, fn, lifecycles) => {
      // p5 runs this hook even when setup() has thrown, the error only reaches us afterwards
      lifecycles.postsetup = function () {
        if (this._setupDone) onSetupDone();
      };
      lifecycles.postdraw = onDrawDone;
    });

    const script = document.createElement('script');
    script.src = 'sketch.js' + location.search;
    script.onload = () => {
      if (failed) return; // e.g. a syntax error, which has been reported already
      if (typeof window.setup !== 'function' && typeof window.draw !== 'function') {
        reportError('The sketch needs a setup() or a draw() function of its own. Sketches that create their p5 '
          + 'object themselves ("instance mode") are not supported.');
        return;
      }
      sketch = new p5();
    };
    script.onerror = () => reportError('The sketch could not be loaded.');
    document.head.appendChild(script);
  }

  function stopSketch() {
    sketch?.remove();
    sketch = null;
    document.body.replaceChildren();
  }

  // ---- public API ---------------------------------------------------------

  function addRunHandler(handlers, what, handler) {
    if (typeof handler === 'function') handlers.push(handler);
    else usageError(`syntalos.${what}(): the argument has to be a function.`);
  }

  // A wrong port is only reported once, this is usually asked for in every draw().
  const wrongFramePorts = new Set();
  function latestFrame(what, portId) {
    if (!findPort(portId, 'in', true) && !wrongFramePorts.has(portId)) {
      wrongFramePorts.add(portId);
      usageError(`syntalos.${what}(): '${portId}' is not a Frame input port. Ports are set up in the Studio.`);
    }
    return latestFrames.get(portId);
  }

  Object.defineProperty(window, 'syntalos', {
    value: {
      get ports() { return ports.slice(); },
      get isRunning() { return running; },
      timeSinceStartUsec: timeUsec,
      timeSinceStartMsec() {
        const usec = timeUsec();
        return usec < 0 ? -1 : Math.round(usec / 1000);
      },
      onData(portId, handler) { addHandler(dataHandlers, 'onData', portId, false, handler); },
      onFrame(portId, handler) { addHandler(frameHandlers, 'onFrame', portId, true, handler); },
      frame(portId) { return latestFrame('frame', portId)?.image ?? null; },
      frameMeta(portId) { return latestFrame('frameMeta', portId)?.meta ?? null; },
      metadata,
      onStart(handler) { addRunHandler(startHandlers, 'onStart', handler); },
      onStop(handler) { addRunHandler(stopHandlers, 'onStop', handler); },
      send,
      event,
      setColumns,
      sendCanvas,
      log(...args) { if (bridge) logToStudio('info', args); },
      _stop: stopSketch,
    },
  });

  // ---- startup ------------------------------------------------------------

  window.addEventListener('DOMContentLoaded', () => {
    new QWebChannel(qt.webChannelTransport, (channel) => {
      bridge = channel.objects.syntalos;
      ports = bridge.ports;
      options = bridge.options;
      running = bridge.running;
      setClockAnchor(bridge.timeAnchor);

      bridge.portsChanged.connect(() => { ports = bridge.ports; });
      bridge.optionsChanged.connect(() => {
        options = bridge.options;
        fitCanvas();
      });
      bridge.timeAnchorChanged.connect(setClockAnchor);
      bridge.runningChanged.connect((nowRunning) => {
        if (nowRunning === running) return;
        running = nowRunning;
        nextCaptureMsec = 0;
        // timeAnchorChanged may only reach us after this, so take the new reading here
        setClockAnchor(bridge.timeAnchor);
        if (running) beginRun();
        else endRun();
      });
      bridge.dataReceived.connect((portId, value) => {
        if (started) {
          callHandlers(dataHandlers.get(portId), value);
        } else if (!running) {
          // data is only sent during a run, so we are about to be told about one (see earlyData)
          earlyData.push([portId, value]);
        }
        // otherwise this sketch was loaded during the run, it gets data once its setup() is done
      });

      connectSocket(bridge.frameSocketUrl);
      startSketch();
    });
  });
})();
