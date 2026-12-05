// Welcome! This is a regular p5.js sketch (https://p5js.org/reference/). The `syntalos`
// object connects it to the other modules of your project:
//
//   syntalos.frame('frames-in')                        the latest video frame, as p5.Image
//   syntalos.onData('rows-in', (row) => ...)           do something whenever a table row arrives
//   syntalos.send('events', ['hello', 42])             send a table row
//   syntalos.event('events', 'circle-turned')          record that something happened, and when
//   syntalos.timeSinceStartMsec()                      milliseconds since the run started
//   syntalos.isRunning                                 true while a run is active
//
// 'frames-in', 'rows-in' and 'events' are ports, they are set up in the panel on the right.
// "What sketches can do" below it lists everything else.

let lastRow = null;
let direction = 1;

function setup() {
  createCanvas(640, 480);
  textFont('monospace');
  textSize(14);

  syntalos.setColumns('events', ['Time [µs]', 'Event', 'Value']);
  syntalos.onData('rows-in', (row) => {
    lastRow = row;
  });
}

function draw() {
  background(20);

  const frame = syntalos.frame('frames-in');
  if (frame) {
    image(frame, 0, 0, width, height);
  }

  // a circle that swings from side to side
  const swing = sin(frameCount / 40);
  noStroke();
  fill(237, 34, 93, 200);
  circle(width / 2 + 160 * swing, height / 2, 60);

  // record an event whenever it turns around during a run
  if (syntalos.isRunning && Math.sign(cos(frameCount / 40)) !== direction) {
    direction = -direction;
    syntalos.event('events', 'circle-turned', direction > 0 ? 'left' : 'right');
  }

  fill(255);
  text(syntalos.isRunning ? `run active: ${(syntalos.timeSinceStartMsec() / 1000).toFixed(1)} s` : 'no run active', 12, 24);
  if (lastRow) {
    text(`last row: ${lastRow.join(' | ')}`, 12, 46);
  }
}
