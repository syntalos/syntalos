/*
 * The Studio page: editor, ports panel, options and console.
 */
(function () {
  'use strict';

  const $ = (selector) => document.querySelector(selector);
  const AUTO_REFRESH_DELAY_MSEC = 900;
  const MAX_CONSOLE_LINES = 500; // same as the console history of the worker

  let studio = null;  // the worker's StudioBridge
  let editor = null;  // a SketchEditor, null while that component is not downloaded
  let autoRefreshTimer = null;

  // ---- console ------------------------------------------------------------

  function addConsoleLine(level, text, line, source) {
    const list = $('#console');
    const atBottom = list.scrollHeight - list.scrollTop - list.clientHeight < 4;

    // a line that repeats the previous one is only counted
    const key = [level, text, line, source].join('\n');
    const last = list.lastElementChild;
    if (last?.dataset.key === key) {
      last.dataset.count = Number(last.dataset.count ?? 1) + 1;
    } else {
      const entry = document.createElement('div');
      entry.className = `line ${level}`;
      entry.dataset.key = key;
      entry.textContent = text;
      if (line > 0 && source === 'sketch.js') {
        const origin = document.createElement('a');
        origin.textContent = `line ${line}`;
        origin.title = 'Show this line in the editor';
        origin.addEventListener('click', () => editor?.showLine(line));
        entry.appendChild(origin);
      }
      list.appendChild(entry);
      while (list.childElementCount > MAX_CONSOLE_LINES) list.firstChild.remove();
    }

    // do not pull the view away from somebody who is reading older lines
    if (atBottom) list.scrollTop = list.scrollHeight;
  }

  // ---- editor -------------------------------------------------------------

  function onSketchEdited() {
    studio.setSketch(editor.text);
    clearTimeout(autoRefreshTimer);
    if ($('#opt-auto-refresh').checked)
      autoRefreshTimer = setTimeout(() => studio.autoRefresh(), AUTO_REFRESH_DELAY_MSEC);
  }

  function play() {
    clearTimeout(autoRefreshTimer);
    if (editor) studio.setSketch(editor.text);
    studio.play();
  }

  // ---- ports panel --------------------------------------------------------

  function fillSelect(select, values, selected, emptyLabel) {
    select.replaceChildren();
    if (emptyLabel !== undefined) select.add(new Option(emptyLabel, ''));
    for (const value of values) select.add(new Option(value, value));
    select.value = selected ?? '';
  }

  function addPortRow(port) {
    const row = $('#port-row').content.firstElementChild.cloneNode(true);
    row.dataset.direction = port.direction;
    row.querySelector('.dir').textContent = port.direction;
    row.querySelector('.p-id').value = port.id;
    row.querySelector('.p-title').value = port.title;
    fillSelect(row.querySelector('.p-type'), port.direction === 'in' ? studio.inputTypes : studio.outputTypes, port.type);
    row.querySelector('button').addEventListener('click', () => {
      row.remove();
      setPortEditsPending(true);
    });
    row.addEventListener('input', () => setPortEditsPending(true));
    $('#ports-table tbody').appendChild(row);
  }

  function showPorts(ports) {
    $('#ports-table tbody').replaceChildren();
    ports.forEach(addPortRow);
    updateRunControls();
  }

  function editedPorts() {
    return Array.from(document.querySelectorAll('#ports-table tbody tr'), (row) => ({
      id: row.querySelector('.p-id').value.trim(),
      title: row.querySelector('.p-title').value.trim(),
      type: row.querySelector('.p-type').value,
      direction: row.dataset.direction,
    }));
  }

  function addPort(direction) {
    const name = direction === 'in' ? 'input' : 'output';
    const ids = editedPorts().map((p) => p.id);
    let n = 1;
    while (ids.includes(name + n)) n++;
    addPortRow({ id: name + n, title: `${name[0].toUpperCase()}${name.slice(1)} ${n}`, type: 'TableRow', direction });
    setPortEditsPending(true);
  }

  function applyPorts() {
    studio.applyPorts(editedPorts(), (error) => {
      $('#ports-error').textContent = error;
      $('#ports-error').hidden = !error;
      if (!error) setPortEditsPending(false);
    });
  }

  // Changing a port can cut its connections, so nothing happens before Apply is clicked.
  function setPortEditsPending(pending) {
    $('#ports-pending').hidden = !pending;
    $('#btn-apply-ports').classList.toggle('attention', pending);
    studio.setPortEditsPending(pending);
  }

  // While a run is being prepared or active, the sketch can't be stopped (only edited), and the
  // ports and the recording options stay as they are.
  function updateRunControls() {
    const controls = '#ports input, #ports select, #ports button, #recording input, #recording select';
    for (const control of document.querySelectorAll(controls))
      control.disabled = studio.runActive;
    $('#btn-stop').disabled = studio.runActive;
  }

  // ---- options ------------------------------------------------------------

  // option name -> selector of its control
  const OPTION_CONTROLS = {
    auto_refresh: '#opt-auto-refresh',
    capture_enabled: '#opt-capture',
    capture_port: '#opt-capture-port',
    capture_fps: '#opt-capture-fps',
    frame_in_max_fps: '#opt-frame-in-fps',
    fullscreen: '#opt-fullscreen',
    fullscreen_screen: '#opt-screen',
    scale_to_fit: '#opt-scale-to-fit',
    files_dir: '#opt-files-dir',
  };

  function controlValue(control) {
    if (control.type === 'checkbox') return control.checked;
    if (control.type === 'number') return Number(control.value);
    return control.value;
  }

  function showOptions() {
    const options = studio.options;
    const outputs = (type) => studio.ports.filter((p) => p.direction === 'out' && p.type === type).map((p) => p.id);
    fillSelect($('#opt-capture-port'), outputs('Frame'), options.capture_port, '(none)');

    // a screen that is not connected right now stays selected, it may be back for the next run
    const screens = studio.screens;
    const missing = options.fullscreen_screen && !screens.includes(options.fullscreen_screen);
    fillSelect($('#opt-screen'), screens, options.fullscreen_screen, '(primary screen)');
    if (missing) {
      $('#opt-screen').add(new Option(`${options.fullscreen_screen} (not connected)`, options.fullscreen_screen));
      $('#opt-screen').value = options.fullscreen_screen;
    }

    for (const [name, selector] of Object.entries(OPTION_CONTROLS)) {
      const control = $(selector);
      if (control.type === 'checkbox') control.checked = options[name];
      else if (control.tagName !== 'SELECT') control.value = options[name];
    }
    $('#canvas-size').textContent = options.canvas_size.join(' × ');
    $('#opt-media-access').value = studio.mediaAccess;
    $('#files-path').textContent = studio.sketchFilesPath || 'Save the project to get a folder for the files of the sketch.';
  }

  // ---- status -------------------------------------------------------------

  const STATE_LABELS = {
    initializing: 'Starting',
    idle: 'No run active',
    preparing: 'Preparing run',
    ready: 'Run is about to start',
    running: 'Run active',
    error: 'Stopped by an error',
  };

  function showState() {
    const state = studio.moduleState;
    $('#status-state').textContent = STATE_LABELS[state] ?? state;
    $('#status-state').className = `pill ${state === 'running' ? 'ok' : state === 'error' ? 'bad' : ''}`;
    updateRunControls();
  }

  function showAssetsStatus() {
    const status = studio.assetsStatus;
    $('#status-assets').textContent = `p5.js ${studio.p5Version}`;
    $('#status-assets').hidden = status !== 'ready';
    $('#asset-banner').hidden = status === 'ready';
    $('#asset-banner-text').textContent = {
      missing: 'p5.js and the editor have to be downloaded once before sketches can be written and shown.',
      corrupt: 'The downloaded copy of p5.js or the editor is outdated or damaged and has to be downloaded again.',
      downloading: 'Downloading p5.js and the editor …',
    }[status] ?? '';
    $('#btn-download').hidden = status === 'downloading';
  }

  // ---- startup ------------------------------------------------------------

  function connectControls() {
    $('#btn-play').addEventListener('click', play);
    $('#btn-stop').addEventListener('click', () => studio.stopSketch());
    $('#btn-stage').addEventListener('click', () => studio.showStage());
    $('#btn-fullscreen').addEventListener('click', () => studio.setStageFullscreen(!studio.stageFullscreen));
    $('#btn-download').addEventListener('click', () => studio.downloadAssets());
    $('#btn-add-in').addEventListener('click', () => addPort('in'));
    $('#btn-add-out').addEventListener('click', () => addPort('out'));
    $('#btn-apply-ports').addEventListener('click', applyPorts);
    $('#btn-open-files').addEventListener('click', () => studio.openSketchFiles());
    $('#btn-clear-console').addEventListener('click', () => $('#console').replaceChildren());

    // send only the changed option, to not overwrite others with stale values
    for (const [name, selector] of Object.entries(OPTION_CONTROLS))
      $(selector).addEventListener('change', (ev) => studio.setOptions({ [name]: controlValue(ev.target) }));
    $('#opt-auto-refresh').addEventListener('change', () => clearTimeout(autoRefreshTimer));
    // media access is a per-user setting, not stored in the project
    $('#opt-media-access').addEventListener('change', (ev) => studio.setMediaAccess(ev.target.value));

    document.addEventListener('keydown', (ev) => {
      if (ev.ctrlKey && ev.key === 'Enter') {
        ev.preventDefault();
        play();
      }
    }, true);
  }

  window.addEventListener('DOMContentLoaded', () => {
    new QWebChannel(qt.webChannelTransport, (channel) => {
      studio = channel.objects.studio;

      // without the editor component, the banner offers to download it
      if (window.SketchEditor) {
        editor = SketchEditor.create($('#editor'), onSketchEdited);
        editor.text = studio.sketch;
      }
      connectControls();
      showPorts(studio.ports);
      showOptions();
      showState();
      showAssetsStatus();

      studio.sketchChanged.connect(() => { if (editor) editor.text = studio.sketch; });
      studio.portsChanged.connect(() => {
        // do not throw away what is being edited
        if ($('#ports-pending').hidden) showPorts(studio.ports);
        showOptions();
      });
      studio.optionsChanged.connect(showOptions);
      studio.screensChanged.connect(showOptions);
      studio.stateChanged.connect(showState);
      studio.assetsStatusChanged.connect(showAssetsStatus);
      studio.stageFullscreenChanged.connect(() => {
        $('#btn-fullscreen').textContent = studio.stageFullscreen ? 'Leave fullscreen' : 'Fullscreen';
      });

      // Show the console output from before this window was opened. Lines that arrive
      // before the history are contained in it, so they are skipped.
      let historyShown = false;
      studio.consoleMessage.connect((...entry) => {
        if (historyShown) addConsoleLine(...entry);
      });
      studio.consoleHistory((history) => {
        for (const entry of history) addConsoleLine(...entry);
        historyShown = true;
      });
    });
  });
})();
