/*
 * The connection for video frames, kept in a Web Worker. The page is busy drawing
 * the sketch, and a frame that is sent from there only leaves in small pieces
 * between two draw() calls, which takes many times longer than from here.
 *
 * The page posts the address of the socket first, then the frames to send.
 * We answer 'open', 'sent' (the previous frame has left) or 'error', and pass
 * the frames Syntalos sends on to the page as they arrive.
 */

'use strict';

let socket = null;

function reportWhenSent() {
  if (socket.bufferedAmount > 0) setTimeout(reportWhenSent, 1);
  else postMessage('sent');
}

onmessage = ({ data }) => {
  if (data instanceof ArrayBuffer) {
    socket.send(data);
    reportWhenSent();
    return;
  }

  // the first message is the address to connect to
  socket = new WebSocket(data);
  socket.binaryType = 'arraybuffer';
  socket.onopen = () => postMessage('open');
  socket.onerror = () => postMessage('error');
  socket.onmessage = (ev) => postMessage(ev.data, [ev.data]);
};
