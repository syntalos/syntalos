Version 3.3.0
-------------
Released: 2026-12-12

### Notes:
 * This release introduces EDL Doctor, to repair interrupted Syntalos recordings.
   It may help out in an emergency, to recover broken data. It can also be used to fold externally
   generated data (e.g. from SpikeGLX) into the EDL directory layout.
 * This release introduces support for p5.js, for artistic and latency-insensitive display
   and visualization purposes.
 * A new module for Weft-based serial communication with Raspberry Pi Pico devices was added,
   for low-latency, hardware-timestamped serial I/O.

### Features:
 * weft-io: New module to interface with hardware that uses the Weft serial protocol
 * p5sketch: New module to write scripts with p5.js for visual displays (if latency is not a concern)
 * videorecorder: Allow selecting the encoder speed preset
 * videorecorder: Simplify setting the SVT-AV1 level of parallelism
 * videotransform: Update icon to be a bit more visually distinct
 * intan-rhx: Sync with upstream: 3.5.0 -> 3.5.2
 * pyscript: Service the link via its event fd instead of polling it
 * cpp-workbench: Run the example template in a Qt event loop
 * spikeglx: Provide the remote side with the dataset name we picked as well
 * zarrwriter: Update the array metadata with every chunk
 * mlink: Allow mlink modules to mark output ports as dormant
 * mlink: Add an event file descriptor to service the link from an event loop
 * mlink: Report everything the link has to do on its event descriptor
 * datactl: Make the logging macros public API
 * python: Expose the event descriptor of the link
 * modules: Allow setting the module color in module.toml
 * tests: Skip tests that need network access if SY_TEST_NO_NET is set
 * Update the Syntalos logo icon
 * graph: Mark a failed module with a pulsing red frame and halo, instead of red tint
 * datactl: Sync tsync entries to disk while a run is in progress
 * datactl: Implement provisional saving of EDL metadata
 * datactl: Add functions to check and repair broken tsync files
 * engine: Save provisional experiment metadata early in a run
 * edl: Implement EDL data loading from disk
 * edl: Make sure saved metadata survives a power loss scenario
 * edl: Save a dataset's valid metadata even if some of its data is invalid
 * edl: Fix file names of data when it is registered
 * engine: Keep a run with a stalled module recoverable
 * Add EDL Doctor: Repairs broken EDL data and merges external data in

### Bugfixes:
 * camera-arv: Compare restored camera features by name, not by position
 * camera-lc: Apply resolution and framerate changes to the camera right away
 * camera-lc: Follow libcamera's hotplug notifications to refresh cameras
 * videorecorder: Find recorded files by the name they are written with
 * videorecorder: Fail if SVT-AV1 rejects one of our parameters
 * videorecorder: Keep live SVT-AV1 encoding at a level of parallelism of 4 to 5
 * pyscript: Run scripts as __main__
 * pyscript: Service the link via its event descriptor while idle
 * pyscript: Quit on a termination signal while idle
 * hwline-userctl: Read all pending readings since the last tick
 * hwline-userctl: Let inputs choose a pull resistor, fix pin setup
 * zarrwriter/jsonwriter: Store the line IDs of line streams
 * python: Add PULL_DEFAULT line mode and LinePull, make flags IntFlags
 * python: Report a module as not running once a shutdown is pending
 * mlink: Make the rate limit of input ports work again
 * mlink: Forget the input rate limits of a worker that is restarted
 * mlink: Apply port titles on port change requests, not just at creation
 * mlink: Line-buffer the output of module workers
 * mlink: Tell workers when a port change was refused
 * mlink: Use our iceoryx2 config for the signal handler node
 * mlink: Don't hand out the previous run's default dataset
 * mlink: Save module metadata even if a run is never stopped properly
 * mlink: Refuse to add data to EDL groups that don't belong to the current run
 * mlink: Don't silently drop attributes set on EDL groups
 * mlink: Use the master experiment time origin for workers
 * graph: Keep all connections when a module changes its ports
 * tests: Show the output of Syntalos when a project test times out
 * engine: Be more explicit before deleting an unfinished recording
 * engine: Delay & debounce USB hotplug events
 * uuid: Only accept canonical UUIDs from hex strings
 * edl: Never list a file twice when resolving scan patterns
 * edl: Atomically replace EDL metadata files
 * edl: Remove an outdated attributes file when a unit has no attributes
 * edl: Flush a unit's directory only once, and only fail if flushing fails
 * edl: Report problems with scanning a dataset for its data
 * edl: Only remove attributes files a unit wrote or loaded itself
 * edl: Never let data take the name of the metadata describing it
 * edl: Let only Syntalos save the groups of modules in their own process
 * datactl: edl: Sort files that share a suffix without it
 * project: Refuse loading a project with the wrong file extension

### Miscellaneous:
 * Enable Qt's strict compile mode for the whole project
 * mlink: Add a function to run code in the main link event thread
 * videorecorder: Define the framerate limit of SVT-AV1 in the codec table
 * tests: Check EDL data of a module running in its own process

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 3.2.2
-------------
Released: 2026-10-28

### Features:
 * ui: Make Ctrl+Space the start/stop run action
 * Make all keyboard shortcuts configurable
 * log: Increase log latency slightly for lower CPU overhead
 * fabric: Add "workers" API for tasks a module runs outside the main thread
 * modules: Run all modules using the new thread-worker architecture
 * mlink: Add method for module processes to receive name changes

### Bugfixes:
 * audiosource: Let the latest timed command decide when playback resets
 * canvas: Only upload new images to the texture
 * canvas: Speed up histogram computation and save/restore its settings
 * canvas: Reject images with unsupported channel counts
 * camera-arv: Serialize all write access to the Aravis camera
 * camera-arv: Refuse a camera change for as long as the worker exists
 * camera-arv: Read the flip and invert settings right where they are used
 * camera-arv: Keep the preview state apart from external camera use
 * camera-tis: Show the camera name as status right after preparing
 * camera-generic: Let the camera apply control changes itself
 * camera-tis: Fail in prepare() if the camera pipeline is not open
 * camera-tis: Release the pipeline elements the control dialog looks up
 * camera-tis: Forget that the device was lost once its pipeline is closed
 * intan-rhx: Fix build by temporarily allowing deprecated APIs
 * jsonwriter: Write the selected columns in the order of the header
 * jsonwriter: Write float samples with their full precision
 * jsonwriter: Leave a valid file behind if no data arrived
 * miniscope: Fix build with new libminiscope API
 * onix-commutator: Leave the thread loop when the input has ended
 * open-ephys-acq: Treat a prepared run like a running one for channel toggles
 * open-ephys-acq: Keep the board reference to the worker for as long as it exists
 * open-ephys-acq: Fail to initialize if no backend could be set up
 * open-ephys-acq: Disable a channel for real that was muted during a run
 * plot-timeseries: Guard the whole channel and graph layout
 * plot-timeseries: Apply stream metadata straight from the input ports
 * prism: Read the alpha input when combining channels
 * runcmd: Say so if the program could not be started
 * spikeglx: Stop the SpikeGLX run in stop() whenever it is still active
 * videorecorder: Do not keep a D-Bus interface object for every run
 * videorecorder: Don't read past the end of image views
 * firmata-io: Do not crash at the end of a run without control input
 * upy-workbench: Collect the connected input ports anew for every run
 * zarrwriter: Accept signal data from sources that name no channels
 * zarrwriter: Check the time unit when storing the sample rate
 * zarrwriter: Free the compression context of an array that is dropped
 * zarrwriter: Check the channel count of sources that name no channels
 * zarrwriter: Complete the arrays even if the worker stopped with an error
 * devel.clock: Notice a stop request during a long interval
 * devel.clock: Handle an interrupted sleep
 * streams: Allow a blocked subscription reader to be interrupted
 * moduleapi: Return the error from initialize() instead of storing it
 * moduleapi: Make raising errors and requesting states safe from any thread
 * audiosource: Apply control commands in a worker
 * runcmd: Watch the process from the main thread
 * Give all delayed single-shot calls a context object
 * eventthread: Do not lose a stop request that arrives early
 * eventthread: Read data that was sent before we listened for it
 * engine: Do not let a slow module thread hold up the stop of other modules
 * rt: Prevent getting killed if a thread overruns its RT budget
 * ui: Properly display runtimes longer than 24h
 * Request an OpenGL 4.1 core profile context by default

### Miscellaneous:
 * meson: Warn about missing field initializers in C++ code again
 * docs: Describe module workers in the contribution guide
 * firmata-io, galdur-stim: Let the notifier disable the notifications
 * spikeglx: Use one connection to SpikeGLX for the dialog and the runs
 * vendor: Bump SpikeGLX-CPP-SDK
 * vendor: Bump ImGui dependency to 1.92.9b
 * ci: Prune old packages from Cloudsmith at release time

### Contributors:
 Matthias Klumpp

Version 3.2.1
-------------
Released: 2026-09-28

### Features:
 * datactl: Add PULL_DOWN and ANALOG LineMode flags for LineReading
 * miniscope: Port to new libminiscope API
 * audiosource: Allow selecting an arbitrary file for playback instead of sound generation
 * plot-timeseries: Add oscilloscope-style sweep mode for the time axis
 * plot-timeseries: Carry held line levels across the sweep wrap
 * videorecorder, zarrwriter: Report item counts as run statistics
 * devel.datasource: Add frame size, channel count and camera-like frames
 * devel.datasource: Add noise to the generated signals, allow more channels
 * devel.datasource: Add option to generate rows at very high speeds
 * example-mlink: Implement frame passthrough
 * mlink: Add a way for modules to access their cache dir
 * Gather & expose all instrumentation data we have as JSON and HTML reports
 * Let modules contribute to run statistics, measure data age in flow meter
 * Port to iceoryx2 0.10.0
 * Give a dedicated exit code if we try to launch Syntalos twice
 * engine: Keep the buffer monitor's peaks for the run statistics
 * Add a benchmark tool to test which loads a system can sustain
 * sybench: Add a GUI with live progress, cancellation and report saving
 * Add option to emit sound cues about the experiment run state
 * Use thread distribution limits on events-dedicated modules
 * Add a D-Bus control interface
 * ui: Improve global config dialog UI

### Bugfixes:
 * Fix build with Eigen 3.4.1
 * videorecorder: Do not warn about inexact colors for lossless grayscale in YUV
 * spikeglx: Ensure suggested stream dataset names won't collide by accident
 * datasource: Fix crash when a scene is deleted in STOP while main thread is still composing
 * plot-timeseries: Avoid port ID collisions
 * mlink: Allow remove and re-registration of same-ID ports
 * engine: Join event threads in module stop order as well
 * Ensure we retain permissions when saving/creating project files
 * Don't remember projects in temp locations in history
 * Remember the last project dir only for interactively opened projects
 * Raise default fd limits

### Miscellaneous:
 * Avoid more string conversions on the caller side in the module API
 * ci: Install newer Rust toolchain when on Debian Stable
 * Die in style on SIGINT and SIGTERM
 * engine: Release unused memory after a run

### Contributors:
 Matthias Klumpp

Version 3.2.0
-------------
Released: 2026-09-06

### Features:
 * spikeglx: Add new module to interface with a SpikeGLX instance on the network
 * spikeglx: Publish digital channel groups as line events
 * camera-arv: Build this module with -O3
 * videorecorder: When deferred-encoding, store the intermediate as FFVHuff
 * videorecorder: Preserver FFV1 16 bits pixel format in recordings
 * datactl: Add SignalBlockI16 signed 16-bit signal block type
 * projectfile: Ensure deterministic module load order & robust section IDs
 * Make project files fully deterministic
 * Pass the full RunInfo struct to module prepare() and expose it over MLink
 * Write a persistent logfile and add a viewing diagnostic tool for logs
 * videorecorder: Write a logfile for the encodehelper as well
 * Add quick-open option for recent projects
 * Measure project disk space consumption and warn early if we might run out of space
 * Refine memory pressure readings by looking at PSI, refactor resource monitoring
 * engine: Monitor resources slowly, unless there is an issue, then look more often
 * ui: Add new widget to show more complex run notes in a better layout
 * python: Add set_status_message function

### Bugfixes:
 * open-ephys-acq: Capture start offset slightly closer to the board run command
 * open-ephys-acq: Never unload the liboni library once it was loaded
 * open-ephys-acq: Apply our driver-pinning earlier
 * plot-timeseries: Ensure graphs of edge-triggered sources remain always visible
 * canvas: Survive recreation of the OpenGL context
 * camera-arv: Recycle the decoder's output buffer between frames
 * camera-arv: Copy Mono8/Mono16 frames instead of unpacking them
 * camera-arv: Never index a partially described enumeration
 * camera-arv: Actually mark the module as running while its worker thread is up
 * camera-arv: Increase frame queue size for slow FPS
 * camera-arv: Prevent crashing due to empty QArvEnumeration
 * camera-tis: Fix corrupted and mislabeled 16-bit grayscale frames
 * videorecorder: Make lossless encoding fully lossless for color images
 * videorecorder: Add an option to record colors exactly
 * videorecorder: Keep the lossless checkbox in sync with the codec
 * videorecorder: Refuse odd frame dimensions, and stop producing them
 * videorecorder: Drop stale Matroska hint, document raw VFW log warning
 * videorecorder: Fix frame buffer leak on file slice rollover
 * videorecorder: Do not let a quality of zero be silently discarded
 * videorecorder: Harden settings dialog against inconsistent loaded state
 * videorecorder: Fix VP9 lossless encoding
 * videorecorder: Prevent GUI from overriding the loaded lossless setting
 * videorecorder: Fix AV1 VAAPI
 * videorecorder: Preserve exact-color encode metadata
 * videorecorder: Preserve exact colors for deferred encoding
 * videorecorder: Preserve raw gray16 in Matroska
 * videorecorder: Warn about signed gray16 input
 * videorecorder: Convert gray16 to native byte order
 * videorecorder: Test raw gray16 Matroska round-trip
 * videotransform: Keep even crop regions in bounds
 * videotransform: Keep scaled frame dimensions even
 * Guard against full disks when writing tsync files deferred video encoding
 * imgui: Survive recreation of the OpenGL context
 * imgui: Give the renderer and its window wrapper a single owner
 * mlink: Fail nicer when publishing a sample fails
 * mlink: Ensure the master will never abort if an iox send fails
 * Guard against IOX node creation failures
 * rtkit: Don't use the XDG portal if we don't have to
 * Work around a KTextEditor crash with frameworks == 6.28
 * Fix build with GCC 16
 * engine: Fix lost-wakeup race on the run start barrier
 * fabric: Keep subscription suspension consumer-owned when a stream (re)starts
 * fabric: Stop DataStream from writing the suspension flag of its subscriptions
 * engine: Warn if an inactive module's input queue still holds data at run end
 * mlink: Skip output forwarder when every destination module is dormant

### Miscellaneous:
 * camera-arv: Move decoder tests into faster unit test
 * videorecorder: Cover all raw Matroska pixel formats in the round-trip test
 * datactl: Add a helper for recycling image buffers safely
 * datactl: Make signal-block consumers type-agnostic
 * logging: Enable IOX debug logging if we are in verbose mode
 * logging: Improve GLib log handler & cache root logger
 * fabric: Namespace misc util functions
 * tests: Make inactive-subscriptions scenario cover Python -> disabled module

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 3.1.1
-------------
Released: 2026-06-12

### Bugfixes:
 * datactl: Make new-style tsync files distinguishable from older ones and pass edlio validation
 * udev: Properly detect installed udev rules again
 * videorecorder: When recording sections, ensure we can't end up with no-frame files
 * camera-arv: Display status message on FPS mismatch
 * camera-arv: Make FPS sentinel adaptive instead of a fixed number
 * camera-lc: Refactor to fail fast if requests don't complete after 10 sec
 * camera-lc/generic: Check framerate adaptively every 2sec

### Miscellaneous:
 * tests: Validate generated datasets from GUI tests using edlio

Version 3.1.0
-------------
Released: 2026-06-08

### Features:
 * Use dynamic port selector in Zarr/JSON writers
 * datactl: Allow for more SignalBlock typecasts
 * Streamline EDL data-file basename slug creation algorithm and logic
 * ui: Animate overloaded connections
 * meson: Add negative-list to disable specific modules
 * flowmeter: Add stream flow meter debugging helper module
 * open-ephys-acq: Suggest proper output data names for streams
 * open-ephys-acq: Read digital input lines and export them as stream
 * open-ephys-acq: Auto-enable ADC/AUX if any one of their channels is selected
 * jsonwriter/zarrwriter: Add the ability to save raw TTL line readings
 * latencycheck: Add histogram display and make module a non-developer module
 * plot-timeseries: Add support for plotting raw TTL line readings
 * signalfilter: New module to apply IIR filter chains to signals
 * videotransform: Add Mirror and clockwise Rotate transforms

### Bugfixes:
 * udev: Ensure our rules run before 73-seat-late.rules
 * engine: Streamline niceness/realtime handling against the RtKit budget
 * engine: Estimate connection heat based on items size+count, not just count
 * fabric: Avoid unnecessary syscalls when notifying event handlers
 * mlink: Always process control-events on sample-independent event source
 * mlink: Fix backpressure and never drop samples on overloaded connections
 * imgui: Don't write a unneeded imgui.ini into the working directory
 * imgui: Ensure text fields are editable
 * imgui: Make sure the current locale decimal point is properly respected
 * camera-arv: Gate teardown and don't capture thread stack objects
 * camera-generic: Don't resize received frames, set framerate early
 * camera-generic: Prevent log spam for normalized-scale property read-backs
 * camera-generic: Pull supported resolutions from V4L
 * camera-lc: Add new libcamera-based module for capture from UVC devices
 * canvas: Simplify the display speed adaptation logic
 * canvas: Set a larger default canvas size
 * open-ephys-acq: Address all compiler warnings
 * open-ephys-acq: Align value scaling to what the Open Ephys GUI does as well
 * open-ephys-acq: Shift start timestamp to recorded start time
 * open-ephys-acq: Add buffer-aware timesync support
 * plot-timeseries: Drop removed channels from list if source metadata changes
 * plot-timeseries: Remember manually-set y-axis limits in project settings
 * plot-timeseries: Use XXH3 in channel-color algorithm for deterministic colors
 * videorecorder: Don't fail when deferred-encoding very short video chunks
 * videorecorder: Drop misleading log warning when recording raw video
 * json/zarrwriter: Properly write sampling rate into metadata as well
 * zarrwriter: Use a softer color that looks even less like the error color

### Miscellaneous:
 * vendor: Update liboni
 * ci: Implement basic resource usage instrumentation
 * ci: Perform optimized test builds
 * ci: Release with combined source tarballs
 * debian: Drop PPA upload helpers
 * tests: Add more complex signal viewer helper script
 * plot-timeseries: Port internals to use std::string instead of QString

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 3.0.0
-------------
Released: 2026-05-24

### Notes:
 * All externally-accessible APIs of Syntalos, such as libsyntalos-mlink, -datactl and the Python
   interface, have stopped depending on Qt and now only depend on GLib and the C/C++ standard
   libraries. This ensures better compatibility, especially in Python environments, but it also
   breaks *all* APIs. External modules will need to be ported to the new interfaces, and will
   not work with this release.
 * This release switches from the iceoryx1 IPC middleware to iceoryx2. This may impact
   latencies to any module that uses the Syntalos MLink API, such as the "Python Script" modules.
   So far, latency has been better than before, but please re-test your individual experiments!
 * This release uses the mimalloc allocator for many operations, which performs a lot better in
   tests within Syntalos' heavily threaded environment. It also reduces memory usage significantly
   during certain operations. This is a major change, please report any issues with memory management
   that you may encounter. All external APIs and processes retain the default allocator.
 * Some new modules have been added: A "Zarr Writer" module for writing Zarr array stores,
   a "Prism" module for splitting/merging/removing frame color channels and a preview module
   for the "Open Ephys AcqBoard". The latter is not yet finished, use it only for testing!
 * Syntalos can now be controlled over the network, or control other Syntalos instances over the
   network, allowing for even larger experiments on a fleet of computers that may even run different
   operating systems. Check the documentation for information on how to use this feature!
 * Besides the unique ID for every recording, Syntalos can now also create a human-friendly,
   but less-unique moniker for recordings. You can enable this feature in the project settings.
 * Support for the SDK required by the `camera-tis` module has been discontinued by
   The Imaging Source. This module is therefore disabled by default, and may not longer be built
   for all our platform targets.
 * This release renames multiple data types, like the SignalBlock types, to include their precision,
   and also changes the Firmata types to be more generally applicable and less protocol-specific.
   This change requires changes in external module code, and potentially in custom "Python Script"
   scripts as well. Check the porting guide in the documentation for a summary of the changes,
   with code examples to make porting easier.
 * Some data streams can now be cast into each other, e.g. from uint16 precision matrices
   into int32 matrices. Syntalos indicates type-casting streams in the UI. When downcasting
   data, make sure the source range actually fits into the target type.

### Features:
 * Add proper, explicit support for Wayland, making use of xx-zones if available
 * engine: Improve start/stop ordering function
 * engine: Decide slightly smarter thread niceness allocations when constrained
 * Allow modules to transitively mark their ports as dormant
 * Allow adding the wall clock time to storage directory names
 * Allow setting project export directory order
 * Allow user to set arbitrary export path component order
 * Give user the option to save data into a flat directory hierarchy
 * ui: Improve module selector dialog filter behavior
 * ui: Add UI and settings elements for network control support
 * ui: Improve board graph cursor-only navigation
 * ui: Add a visual stream type casting indicator
 * Refactor stream type system to allow connecting "compatible" ports
 * Port Syntalos from iceoryx1 to iceoryx2 v0.9.0
 * ipc: Adapt interfaces for iox2
 * ipc: Add simple ping request to check if a worker process is alive
 * datactl: Permit use of mimalloc for serialized data, reuse memory regions if possible
 * datactl: Finish implementation of sample buffer reuse
 * datactl: Always include frame type by default, but allow to disable it
 * datactl: Port away from Qt to only use standard C++ types.
 * datactl: Replace Qt logging with external dispatch function
 * Drop utils library and fold it into fabric or datactl
 * rtkit: Use GDBus instead of QDBus
 * Refactor stream metadata handling to not use Qt
 * mlink: Rebuild dirty waitset sooner and allow setting a custom event function
 * mlink: Add IPC API level check, replacing the previous handshake ping
 * mlink: Add API to set worker working-dir
 * mlink: Remove Qt dependency
 * mlink: Allow modules to configure async-start behavior individually
 * mlink: Make port registration behavior identical for Python and C++
 * mlink: Allow modules to save data in any state, like all other modules
 * mlink: Give linked modules full access to EDL storage facilities
 * mlink: Permit OOP modules access to synchronizer infrastructure
 * Use mimalloc as OpenCV matrix allocator
 * Use mimalloc as polymorphic allocator, use PMR types across component bounds
 * Pin public library's min/max GLib version
 * Generalize the Firmata stream data types into generic hardware line controls
 * datactl: Make copy actions on stream datatypes explicit
 * Use row-major ordering for our default matrix types
 * fabric: Allow modules to attach arbitrary callables to be called on new-data
 * fabric: Create new, shared logging system
 * Refactor default module logging system
 * logging: Relay Qt log messages through Quill loggers
 * Add Zarr writer module
 * Add new "prism" module to split or merge image color channels
 * Add new experimental open-ephys-acq module
 * audiosource: Allow selection of target audio device
 * audiosource: Properly tear down pipeline when module is removed
 * cpp-wbench: Fix build with IPC changes, make awaitDataForever event-loop agnostic
 * cpp-workbench: Use newer Qt, C++ and work better with recent Meson
 * canvas: Ensure submatrices are cloned before deferred use
 * camera-arv: Avoid QByteArray refcounting in image acquisition path
 * camera-arv: Apply deferred settings if camera shows up late
 * camera-arv: Replace udev rules with upstream-proposed one
 * plot-timeseries: Improve performance at high-frequency input
 * plot-timeseries: Start with signals being invisible by default
 * plot-timeseries: Drastically improve render performance
 * pyscript: Add native option to run script under gdb
 * pyscript: Set unbuffered Python externally, instead of from within the worker
 * table: Pick better column width defaults
 * zarrwriter: Enabled checksumming for zstd-compressed blocks
 * zarrwriter: Add write checkpoints to increase robustness
 * Streamline Python doc generation
 * python: Auto-relaunch a Python-based module that crashed during a run
 * python: Actually honor the "use base venv for pyscript" setting
 * python: Automatically recreate out-of-date virtualenvs
 * python: Use ByteVector instead of QByteArray where possible
 * python: Order ports last, so they know about data types
 * python: Don't explicitly register VectorDouble
 * python: Allow Python modules to dynamically declare their ports at runtime
 * python: Add converters for new variant types
 * python: Map size metadata to an explicit type
 * python: Make Python modules run standalone, without wrapper
 * python: Allow read access to callback properties
 * python: Identify data types by their typeId, not strings
 * python: Improve type annotations and API descriptions
 * python: Properly express type conversions with different input/output types
 * python: Allow Python modules to have their process auto-renamed
 * python: Add object-based convenience functions for hardware line commands
 * python: Make API for SecondaryClockSynchronizer available
 * python: Fix numpy annotations and create docs from stub file
 * Streamline settings handling in out-of-process modules
 * vendor: Update imgui & implot
 * vendor: oni: Build the FT600 ONI driver as well
 * edl: Use UUIDv7 for UUIDs
 * edl: Allow supplying a UUID externally when creating a new collection
 * Read module categories from a TOML list, if possible
 * Move metatype registration for Qt out of datactl and into the main app
 * Split project-file writing code into its own file
 * Implement support for controlling Syntalos via the network
 * Improve lifecycle & cleanup when running under remote control
 * Add facilities to create monikers for data
 * Save interval run settings with project files
 * Add data scale transform metadata to signal blocks
 * Split ImGui code into an internal helper shared library
 * Add a "What's new?" dialog when upgrading from a previous release
 * tests: Allow scripts to run arbitrary validator helpers
 * tests: Expand OOP test scenarios, add prism smoketest
 * tests: Add tests for new IPC serialization
 * tests: Test both the network controller and network listener

### Bugfixes:
 * engine: Ensure modules are set to initialized after succeeding init
 * engine: Move hotplug event notification into the UI event loop
 * engine: Ensure IPC/UI data after stop is explicitly drained
 * engine: Don't commit metadata on active streams
 * engine: Mark inactive modules dormant early, to allow dormancy propagation
 * Ensure we correctly install & detect udev rules
 * ipc: Stop sample publishers from talking to themselves
 * ipc: Suspend unneeded streams in split-stream scenarios
 * ipc: Ensure async arriving metadata is committed before the deadline
 * ipc: Ensure late-joining modules are connected properly on slow startup
 * Allocate thread niceness in a smarter way, respecting limits
 * mlink: Don't wait for requests on dead modules
 * mlink: Ensure we do not access iox resources from two threads when stopping
 * mlink: Defer input-subscriber reset when stop() was called
 * mlink: Improve port topology and metadata negotiation determinism
 * mlink: Properly handle exclusive mlink->mlink and mixed-type subscriptions
 * mlink: Wait for reply even in ERROR state when sending a stop request
 * datactl: ipc: Ensure non-continuous frames are transmitted correctly
 * Autoload OOP extension modules from supported directories as well
 * ui: Fix up project settings panel header alignments
 * ui: Show windows via queued callbacks to avoid QXcbEventQueue race
 * ui: Fix initial settings window positioning on X11
 * ui: Prevent the graph from sometimes jumping around on clicks on empty space
 * plot-timeseries: Make context menu text and labels show up again
 * plot-timeseries: Modernize render adaptor for newer ImGui
 * plot-timeseries: Refactor to display graphs efficiently in a compact layout
 * plot-timeseries: Burn less CPU/GPU compute at idle
 * videotransform: Don't touch ROI if crop selection dialog result is unchanged
 * videotransform: Round deterministically when adjusting for crop selector zoom
 * videotransform: Safeguard against lying input sources
 * camera-arv: Only rescan if USB devices arrived/changed, but not if one left
 * camera-arv: Reapply settings faster
 * camera-arv: Don't construct full ArvCamera just to read id/vendor/model
 * camera-arv: Exit earlier when finishing to apply camera settings
 * camera-arv: Do not try to run a camera that reported a bad payload size
 * camera-arv: Improve robustness in case camera is unplugged between runs
 * camera-arv: Sync GUI to a reconnecting device
 * camera-arv: Propagate image rotation to output size metadata
 * firmata-io: Don't build in debug mode
 * Fix rare crash in videotransform due to stale event callbacks from old runs
 * python: Don't idle & unnecessarily kill Python modules on error-shutdown
 * python: Convert even non-str sequences into str sequences for TableRow
 * python: Don't reload script on prepare for persistent workers
 * python: Perform a cleaner reset when loading a script over an existing one
 * python: Move firmata return datatypes instead of copying them
 * python: Allow using print() instead of syl.println()
 * net: Prevent crashes when clicking the network control buttons rapidly
 * net: Ensure we never have an empty instance ID if network control is used
 * tests: Relax time and size limits a bit more, for slow CI
 * tests: Stay noninteractive even when multiple error messages arrive in test mode
 * tests: Give function timer a bit more leeway to work more reliably in containers
 * Prevent guinea pigs from having our tests fail

### Miscellaneous:
 * Add glibc allocator tuning function
 * engine: Make the run routine a bit easier to read with scope guards
 * camera-tis: No longer enable this module by default
 * devel-pyooptest: Run worker through GDB by default, if available
 * Move vendored code to a toplevel directory
 * tests: Add back project UI smoketest framework
 * fabric: Avoid linking against the mlink library
 * Add option to build mimalloc in guarded/strict-debug mode
 * ci: Deploy packages to Cloudsmith instead of GitHub Pages
 * ci: Use debspawn action for package builds
 * ci: Build & test in debspawn containers instead of podman containers
 * ci: Build dbgsym packages on Ubuntu as well
 * debian: Include git while building deb package, for snapshot version numbers
 * debian: Include prebuild static libs for open-ephys
 * README: Add Cloudsmith to sponsors
 * doc: python: Don't show source for pure Python interfaces
 * Add generic mlink example module
 * Update CONTRIBUTING.md
 * tools: Add helper to convert project files into pure text
 * Drop devel.pyooptest: No longer needed debug module
 * Drop -Winline from maintainer flags
 * autoformat: Ensure we have a supported clang-format version
 * modules: Add rpath to all modules

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 2.1.3
-------------
Released: 2026-03-16

### Features:
 * canvas: Implement native support for 16-bit image display via the GPU
 * canvas: Add some performance micro-optimizations for image display
 * camera-arv: Don't try to fetch framerate from nonexistent camera on stop
 * intan-rhx: Sync with upstream: 3.4.0 -> 3.5.0
 * videotransform: Add a nice region selector GUI to the crop transform
 * videotransform: crop: Add a value reset button
 * videorecorder: Improve frame allocation function
 * videorecorder: Improve delayed encoder by recycling buffers in video reader
 * Permit triggering an ephemeral run via command-line options
 * datactl: Optimize stream submission copy/move semantics
 * datactl: Performance & correctness optimizations for timesync algorithm
 * ui: Add action to create a new, blank project
 * ui: Make less dialogs blocking dialogs
 * ui: Determine better primary module color
 * python: Add some convenience helpers for data timestamps as integers

### Bugfixes:
 * engine: Don't allocate in child or use execvp in clone3 fallback path
 * engine: Ensure input to disabled modules is suspended
 * engine: Check for memory pressure a little more often
 * Avoid race condition if two modules try to use the same dataset name
 * Fix build stalling on Wayland
 * camera-arv: Return non-broken frames when ROI is adjusted
 * camera-arv: Sanity-check returned frames
 * canvas: Reinitialize if channel count changes as well
 * canvas: Fix black frames for oddly sized frames or crops
 * videorecorder: Fix off-by-one frame indices
 * videorecorder: Enforce minimum frame dimensions
 * videorecorder: Minor memory leak fixes
 * videorecorder: Fix timestamp units for deferred encoding, match writer
 * videorecorder: Use fractional fps instead of truncating to integer
 * videotransform: crop: Properly set spinbox ranges
 * ui: Fix windows not being called to the front on user request on Wayland
 * ui: Fix second pool size assignment spinbox

### Miscellaneous:
 * datactl: Add time conversion helper constants
 * datactl: Fix missing by-reference frame constructor
 * rtkit: We actually need at least 100ms RLIMIT_RTTIME (not µs, fix warning)
 * tests: Improve application project launch automation options
 * Add back built-in explicit asan instrumentation support
 * dist: Split package building into configure & build step
 * ci: Run tests on one arm64 machine
 * ci: Overhaul release construction pipeline
 * Update missing-hardware-support info URL
 * tests: Add moving average regression test for timesync

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 2.1.2
-------------
Released: 2026-02-14

### Features:
 * datactl: Stop using Qt in any streamed data type, reduce memory copies

### Bugfixes:
 * Adjust for new component-ID of USBView for on-demand installation
 * fabric: Rely on our own terminal emulator instead of spawning an external one
 * debian: Explicitly add python-virtualenv as runtime dependency
 * debian: Add runtime dependency on pyqt6
 * Set identical version information everywhere
 * crashreport: Find coredumps more reliably
 * cpp-wbench/upy-wbench/pyscript: Set editor language mode instead of highlight mode
 * ui: Don't unlock GUI in module-init-done when part of a loading sequence
 * camera-arv: Fix an unhandled corner case in ROIcomboBox
 * camera-arv: Guard against GUI crashes if camera disappears / was never found
 * camera-arv: Log a better warning when loading incompatible settings
 * camera-arv: Never serialize RO feature nodes into settings data
 * camera-arv: Do not needlessly reload the same camera on GUI actions
 * camera-arv: Only quit running *user*-initiated stream when closing settings
 * camera-arv: Ensure framerate bounds are reflected in the GUI
 * camera-arv: Handle empty/null camera serials in save data
 * camera-arv: Explicitly & separately store gain/exposure
 * camera-arv: When applying a ROI, read back the ROI the camera actually used
 * camera-arv: Ensure slider float values are clamped to target range
 * camera-arv: Do not load old or broken config data
 * camera-arv: Avoid MTU warnings for non-GigEVision cameras
 * camera-arv: Ensure the realFps variable is always set to the correct value
 * camera-arv: (De)serialize settings consistently
 * camera-arv: Save floats with maximum precision

### Miscellaneous:
 * Use a scope guard to prevent UI interactions on save/load

### Contributors:
 Matthias Klumpp, Victor Negîrneac

Version 2.1.1
-------------
Released: 2025-09-20

### Features:
 * canvas: Optimize render performance
 * canvas: Improve OpenGL shader compatibility
 * camera-arv: udev: Disable powersaving on all USB cameras
 * Position module nodes in free and visible spaces, if possible

### Bugfixes:
 * videorecorder: Prevent deadlock if uninitialized module is stopped prematurely
 * canvas: Do color-conversion on the CPU if we only have GLES
 * canvas: Ensure histogram is displayed correctly on GLES-only platforms
 * videotransform: Modernize code of transformers and make them more robust
 * videotransform: Fix possible data corruption when cropping, minimize deep copies
 * Fix reverse port connections (in->out) by the user when dragging in the GUI
 * camera-arv: Improve behavior if camera rescan is triggered by USB event

### Miscellaneous:
 * ci: Build on Debian Testing (forky) as well
 * ppa: Only include +git part in version string if necessary

Version 2.1.0
-------------
Released: 2025-04-06

### Features:
 * Port to Qt6
 * intan-rhx: Update to 3.4.0
 * Move all configuration under the new Syntalos.org umbrella
 * Allow users to globally configure IPC memory pools
 * Cross out disabled modules instead of changing their opacity

### Bugfixes:
 * Prevent user interactions with the GUI while initializing slow modules
 * Prevent crash when destroying modules containing text editor views
 * Fix quirks with dynamic module loading & mlink perf in Flatpak sandboxes
 * cpp-wbench: Find libraries in a Flatpak sandbox too
 * cpp-wbench: Add missing state transition notifications to the template
 * intan-rhx: Use rpath to make the linker find new deps of lOkFrontpanel
 * debian: Fix PPA build on Ubuntu Noble

### Miscellaneous:
 * logo: Make Syntalos app icon box more "Breeze-like"
 * sp210-pressuresense: Drop the Raspberry Pi Pico pictogram from the icon
 * deeplabcut-live: Update logo image
 * firmata: Make module icons a bit more generic
 * Add CITATION.cff data
 * Sync Flatpak recipe with Flathub

Version 2.0.2
-------------
Released: 2024-11-22

### Features:
 * camera-arv: Display the camera ID when running
 * camera-tis: Use TcamStatistics data to derive timestamp
 * Add new ONIX Coax Commutator module

### Bugfixes:
 * camera-tis: Add timeout when requesting samples & quit on error
 * camera-tis: Stop faster if frame retrieval is unreliable
 * camera-tis: Don't crash if camera connection failed and we try to save settings
 * camera-tis: Improve error reporting on pipeline start a bit
 * camera-arv: Explicitly skip loading any "DeviceTemperature" settings
 * camera-arv: Make changing gain/exposure a bit faster and more reliable
 * camera-arv: Don't pin to CPU cores and make acq threads realtime
 * camera-arv: Use Syntalos RtKit link & increase internal frame buffer
 * debian: Recommend kde-style-breeze for dark theme support
 * engine: Prevent deadlock in stream exporter when we stop too quickly
 * Fix OOM stop configuration option, it will now work again

### Miscellaneous:
 * videorecorder: Don't use newly deprecated FFmpeg API, add fallback for older versions
 * engine: Don't use libusb without context

Version 2.0.1
-------------
Released: 2024-10-01

### Features:
 * Drop module actions menu from API: No module is using this anymore
 * Add option to disable modules in a project without removing them
 * Allow user to define if a module failure should be fatal
 * Add "Rename" action to the modifiers menu
 * Ensure modifiers menu is disabled when module is selected & run is started
 * ui: Remember last-used Syntalos project location
 * galdur-stim: Add spike detection control support code
 * galdur-stim: Ensure we are on the right page when loading settings
 * example-py: Update Python example module
 * example-py: Demonstrate metadata forwarding

### Bugfixes:
 * deb: Don't ignore module dependencies
 * intan-rhx: Make missing OpenCL platforms warning a lot less noisy
 * mlink: Always run Qt event loop when waiting for data
 * mlink: Tell modules when they are stopped, instead of terminating them
 * Fix bad time conversion for Frames transferred via IPC
 * devel-ltest: Don't crash if we are not connected to anything

### Miscellaneous:
 * Add PPA package upload to release workflow
 * README: Just reference module list on the website instead of repeating it
 * Reorganize example configurations into device-dependent and independent

Version 2.0.0
-------------
Released: 2024-08-24

### Notes:
 * This is the first release of the 2.0 series, which contains some significant API changes.
   Please have a look at the documentation of the Python interface specifically to adjust
   any of your custom code.
 * This release changes the used IPC mechanism, reducing its latency greatly and also allowing
   for a lot more capable out-of-process modules. If you are transferring very large chunks
   of data (e.g. excessively large images) between OOP modules (such as PyScript), you may
   encounter issues if the frequency of new data is too high.
   Please file bugs in this case, future releases will address these potential issues.
 * If you are developing modules: The Syntalos core has been broken up into multiple libraries
   and headers with stabilized API, which should make it a lot easier to develop modules.
   Please consult the C++ API documentation for more information!
 * Operations performed by many Syntalos modules should now have a lot lower latency. Give it a try!
 * Some user interface components have been refined and new modules have been introduced!
   Please have a look below for details, or explore the interface on your own.

### Features:
 * videotransform: Add falsecolour/histogram-normalization transformations
 * Implement new IPC mechanism based on Iceoryx
 * Refactor and rework IPC interface and OOP module bindings
 * Rework streaming data type system
 * Refactor Syntalos core into multiple libraries
 * python: Rework Python integration, make Python module independent of pyworker
 * firmata-io: Make module run in a dedicated thread to improve latency
 * firmata-io: Use an event loop in the dedicated thread to listen for data
 * firmata-io: Update device list on USB hotplug events
 * Refactor data types, data storage and clock/sync helpers into their own shlib
 * Make port editor UI a shared UI component
 * pyscript: Use QTermWidget for Python output
 * Introduce a new module state for modules that don't participate in a run
 * cpp-workbench: Add new module for on-the-fly C++ module coding
 * engine: Allow SyThread to be backed by QThread, don't override error state
 * datactl: Add some convenience initializers for FirmataControl
 * Add categorization for modules
 * Update module selection dialog with filter & categorization
 * Categorize all modules
 * Add devel.latencytest: A simple diagnostic module to test (Firmata) latency
 * pyscript/cpp-workbench: Disable default editor save action
 * pyscript/cpp-workbench: Use toolbars instead of main menu in UI
 * Permit modules to limit port types in the port selector
 * upy-workbench: Add module to easily program a microcontroller in Python
 * upy-wbench: Use msec precision for device, but raise to µsec in Syntalos
 * canvas: Move settings into the main window view
 * canvas: Add simple image histogram display
 * Add camera-arv: Aravis-based GenICam support
 * camera-arv: Install udev rules for access to Basler cameras
 * Use higher-precision µsec timestamps for frames and data blocks
 * Use microsecond timestamps explicitly in more places
 * python: Switch from our own cv::Mat<->ndarray conversion to cvnp
 * camera-arv: Allow user access to FLIR cameras
 * galdur-stim: Add new module prototype for the old RT stim processor
 * python: Improve support for standalone Python modules
 * deeplabcut: Port to new Python API
 * python: Auto-reload main Python file of native py-modules on changes
 * ui: When filtering modules, select the first match by default
 * intan-rhx: Update to 3.3.2
 * Allow user to load a project anyway even if some settings failed to load

### Bugfixes:
 * mlink: Forward output ports, fix Python type conversions
 * mlink: Make sure subscribers are allowed to block producers
 * engine: Cleanup resources a bit earlier to save memory on idle
 * Only bubble up the first error to the user per-module, to avoid spam
 * meson: Strip interfering private library linker lines from pc file
 * moduleapi: return the same port again if someone tries to register it twice
 * miniscope: Include frame index in emitted frames
 * Ensure module visual error state is preserved after a failed run
 * Replace, not extend UI lists when re-scanning serial devices
 * videorecorder: Properly handle encoder GAIN and flush last packets
 * Make module select dialog work better with fractional scaling displays
 * utils: Add trailing newline when serializing TOML tables
 * canvas: Render images with higher bit depths correctly
 * table: Don't crash if no input connection was made
 * camera-tis: Enable bidirectional time synchronization
 * camera-arv: Narrow gap between device and system timestamp via constant offset
 * Adjust clock-sync algorithm behavior to be more similar to freq-counter
 * Resolve int overflow when using hi-res times for FirmataData & in Python
 * debian: Use udev rules installed into /usr
 * timesync: clocksync: Smooth out correction offset a bit
 * timesync: Make fluke correction less aggressive, smoother and faster
 * timesync: clock: Attenuate correction speed to current framerate better
 * engine: Stop stream exporter later and safer
 * python: Improve start latency and make 'prepare' behave like in C++
 * engine: Process some UI events while waiting for threads to join
 * ui: Ensure graph view is always resized to make enough space for nodes
 * ui: Highlight last-added node after initialization
 * Try to work around cases where clone3 is blocked by seccomp
 * rtkit: Try to prefer the XDG portal over direct RtKit communication
 * intan-rhx: Fix rare crash if module is stopped before it was fully started

### Miscellaneous:
 * Bump OS and compiler dependency
 * Refine library dependencies to speed up linking a bit
 * Add helper script to update shared code in module Meson definitions
 * intan-rhx: Bump default recording interval to 20min
 * modules: Disable notes for module MOC processing by default
 * Rename component-ID to reflect the software's new home
 * docs: Move documentation to separate repository
 * Update imgui
 * tests: Add some demo projects
 * metainfo: Update homepage URL
 * Rename website and ID to syntalos.org

Version 1.1.0
-------------
Released: 2024-02-22

### Notes:
 * The "traceplot" module has been replaced with "plot-timeseries".
   Older projects may need a bit of manual adjustment to the new module.

### Features:
 * plot-timeseries: Add efficient timeseries plotting module
 * sp210-pressuresense: Add module for the differential pressure sensor
 * Add SP210 pressure sensor firmware
 * jsonwriter: Add module to save data as compressed, Pandas-compatible JSON
 * jsonwriter: Allow encoding of NaN values as NaN
 * traceplot: Drop the module, plot-timeseries replaces it
 * Make all modules provide required metadata to work with the new timeplot module
 * plot-timeseries: Allow user to configure GUI update interval & buffer size
 * intan-rhx: Sync with upstream 3.3.1
 * intan-rhx: Try to sacrifice display refresh speed before buffer overrun
 * intan-rhx: Default to high-efficiency plotting mode
 * table: Make data visibility and data storage configurable
 * miniscope: Improve BNO block stream transfer efficiency
 * streams: Make suspension API accessible to variant streams
 * Switch to C++20
 * datasource: Add demo float signal data source
 * Load project when project file is passed as parameter

### Bugfixes:
 * Fix module loader on older versions of Flatpak / Ubuntu 20.04
 * stream: Make integer sizes for signal types more clearly defined
 * engine: Protect better against wrong event API use with dead subscriptions
 * engine: Attempt emergency save in case of fatal module/thread stalls
 * videorecorder: Improve error reporting for bad metadata
 * Don't prematurely unlock UI on module error
 * Don't draw "fake" connections when user connects ports during a run
 * sysinfo: Don't overflow UI if CPU supports a lot of AVX instructions
 * Rename a few instances of "MazeAmaze"
 * intan-rhx: Work around crash in GUI race condition
 * intan-rhx: Work around widget rendering crash upon module reload on GNOME
 * intan-rhx: Improve error reporting
 * Improve UI when raising very large, complex error messages
 * Fail immediately if any two modules try to write to the same EDL dataset
 * Disable some more UI-blocking dialog actions during a run

### Miscellaneous:
 * docs: Add time series plotter module documentation
 * Increase default size of module select dialog/entries a bit
 * Update dependency information
 * docs: Add a few more examples how to read data without edlio
 * Set a better initial position for managed settings windows

Version 1.0.1
-------------
Released: 2023-12-22

### Features:
 * Add signal block serialization support
 * canvas: Port to modern OpenGL
 * canvas: Port display functions to work with GLES
 * canvas: Add setting to highlight saturated pixels
 * moduleapi: Auto-name windows if window convenience methods are used

### Bugfixes:
 * videorecorder: Set framerate correctly if AVI container is used
 * camera-generic: Ensure pixel format is (re)set before framerate is changed
 * camera-generic: Ensure image dimensions are actually applied again
 * deb: Set build-deps, so shlibdeps are populated correctly

### Miscellaneous:
 * docs: Document the tsync binary format
 * docs: Add "Windows" installation instructions
 * Make options to manage custom Python modules and venvs more obvious

Version 1.0.0
-------------
Released: 2023-08-08

### Features:
 * firmata-io: Allow variable pulse lengths and improve logging
 * pyscript: Add some convenience functions for Firmata handling
 * python: syio: Make Firmata convenience functions members of OutputPort
 * pyscript: Use smaller sample script, move explanations to docs
 * miniscope: Implement support for orientation sensor
 * miniscope: Require libminiscope >= 0.5.0
 * canvas: Implement start/stop/pause controls
 * videorecorder: Disable video slicing by default

### Bugfixes:
 * utils: Don't delay thread for too long in delay()
 * firmata: Ensure pin pulse lengths are clamped to a maximum length

### Miscellaneous:
 * ci: Update action versions
 * Relax module ABI check slightly
 * Add example C++ module
 * Autoformat Python code
 * Autoformat C/C++ code
 * docs: Add small tutorials for beginners
 * docs: Add initial timing verification documentation
 * docs: Add simple documentation for all non-developer modules
 * Add help shortcut to online discussion page

Version 0.8.4
-------------
Released: 2023-05-26

### Features:
 * Add USB connection diagram display to diagnostics toolbox
 * Display smaller status steps when saving a file
 * Allow module icons to be auto-loaded from files instead of embedded resources
 * Allow user to annotate experiment runs with custom comments
 * Drop info message when Syntalos is running in a Flatpak sandbox
 * Make user module locations Flatpak-aware
 * Add emergency fuse to stop if low on system memory
 * Add code for simple Pi Pico-based testpulse generator
 * Add simple circuit drawing for test pulse generator
 * audiosrc: Add simple audio signal generator
 * camera-tis: Port to new tcam 1.0 API
 * intan-rhx: Update to v3.2.0
 * videotransform: crop: Improve performance
 * videorecorder: Make AV1 codec work, allow hardware acceleration for it

### Bugfixes:
 * Make dark/light color scheme switching work with recent Breeze versions
 * Try to break thread deadlocks in misbehaving modules
 * Set no-omit-frame-pointers explicitly when tracing
 * Stop using deprecated Python symbols and migrate to PyConfig
 * Don't complain when eventfd read fails with EAGAIN
 * Allow the direct use of PipeWire in Syntalos
 * Mark HPET as acceptable clocksource
 * Display the proper project name in title, even if it has dots
 * camera-tis: Check for presence of udev rules when module is initialized
 * camera-tis: Skip save/load of read-only properties
 * camera-generic: Allow manually overriding exposure mode as quirk setting
 * camera-generic: Don't scale settings values
 * camera-generic: Allow user to set a capture pixel format (if possible)
 * videotransform: Don't deselect the UI when launching an experiment
 * intan-rhx: Add missing break statements
 * videorecorder: Stop hardcoding render node used for VAAPI
 * videorecorder: Don't crash if deferred encoder initialization fails
 * videorecorder: Make combined hardware & deferred encoding work properly

### Miscellaneous:
 * Apply some stricter compile-time checks
 * Move module icons out of global resources and load from files
 * timesync: Adjust times a bit more slowly
 * timesync: Re-fill buffer vector completely after time adjustment/calibration
 * timesync: intan: Don't wait too long after time adjustment
 * Update rwqueue implementation to latest upstream
 * docs: Update install instructions, add Flatpak info
 * intan-rhx: Silence warnings due to upstream code issues
 * intan-rhx: Reduce time sync tolerance slightly
 * canvas: Slightly modernize OpenGL
 * videorecorder: Only show model name in DRI device selection

Version 0.8.3
-------------
Released: 2022-09-01

### Features:
 * Add initial code to make Syntalos play well with Flatpak sandboxes
 * canvas: Allow for smaller minimum display window size
 * Implement crash reporter tool
 * crashreport: Add a special mode to debug freezes as well
 * videorecorder: Allow using the AV1 codec again
 * Simplify elided label code and make it accessible to modules
 * miniscope: Display device name for camera ID
 * sysinfo: Allow user to easily copy system information
 * runcmd: Allow running commands on host if in Flatpak sandbox
 * intan-rhx: Verify udev rules are present and warn the user if not
 * intan-rhx: Synchronize with upstream Intan RHX 3.1.0
 * Provide pre-rendered logo icons in addition to vector graphic
 * debian: Build separate syntalos-hwsupport package
 * Include hardware support package install state in sysinfo dialog
 * Allow loading modules from user locations
 * Add a few quicklaunch actions for useful tools and websites

### Bugfixes:
 * table: Adjust module icon to dark mode
 * Defer error emission of module errors emitted while running to shutdown
 * canvas: Try even harder to resume image display when we are too slow
 * Find Numpy in more places
 * videotransform: Improve UI a bit and validate crop ROI earlier
 * videotransform: Enforce lower width/height limits
 * debian: Pull in gstreamer1.0-plugins-bad to ensure TIS cameras work
 * Make keyboard-selecting entries possible in all list views
 * engine: Defer storage group destruction until all modules are stopped
 * crashreport: Add hack to grab ptrace permission when analyzing freeze
 * engine: Steal EDL storage groups only after all mod-threads have joined
 * videorecorder: Copy frame before color conversion to prevent crash
 * videorecorder: Use OpenCV's own code for encoder input alignment
 * videorecorder: Unconditionally run pixel format conversion
 * videorecorder: vaapi: hevc: Actually apply constant-quality setting
 * videorecorder: Use gobal headers for hwaccell again
 * Fix build with FFmpeg 5.x
 * Fix rare ordering-related build failure
 * videotransform: Fix single transform entry being non-selectable post-run
 * videorecorder: Try a few more times to reach a new encoder process
 * videorecorder: Fix wrong orientation of encode progress bar with recent Qt5
 * table: Raise window correctly via double-click on module box
 * Ensure leftover temporary data in /var/tmp is cleaned up on reboot
 * Ensure ephemeral run data is not stored on a tmpfs-backed temporary location
 * Apply uaccess tag to udev rules

### Miscellaneous:
 * canvas: Reduce display fps accuracy
 * intan-rhx: Tweak defaults for Syntalos
 * metainfo: Automatically add release information
 * Show Flatpak-needs-testing message when run as Flatpak bundle
 * Update Syntalos logo design

Version 0.8.2
-------------
Released: 2022-01-22

### Features:
 * py: Allow floats to be emitted as table values
 * deeplabcut: Add very simple settings UI
 * Ensure more x86_64 extensions are enabled if possible and useful
 * Use very-cheap vectorization cost model only when it's available
 * timesync: Unconditionally write the last timestamp pair to tsync files
 * Allow intervals of less than a minute for interval runs
 * camera-tis: Save & restore all device settings
 * Add support for dark themes
 * Allow user to select a dark color scheme, more darkness fixes

### Bugfixes:
 * intan-rhx: Don't halt recording if display window is closed
 * intan-rhx: Udev rules should not be executable
 * intan-rhx: Give save thread some time to write the last data to disk
 * intan-rhx: Add hard barrier for tsync timestamps to not go out of bounds
 * intan-rhx: Alter initial offset calculation to be more reliable
 * py: Improve logging, fix venv support
 * py: Increase time we wait until assuming a worker has died
 * py: Show settings correctly if they are called multiple times
 * py: Allow modules to use Qt by injecting the system bindings into their venvs
 * encodehelper: Atomically replace old attributes file
 * Immediately stop interval run if error occurred or run was cancelled
 * Don't create unneeded instance copies in loops
 * Fix build with recent GCC / Glibc versions
 * Adjust to TOML++ API changes
 * timesync: counter: Consider block count when setting initial offset
 * Tweak alignment for a few icons

### Miscellaneous:
 * Improve license explanation in "About" dialog
 * Use the same app version format for our EDL metadata and about dialog

Version 0.8.1
-------------
Released: 2021-09-10

### Features:
 * Auto-switch to registered subject list if no override is set
 * Add easy way for modules to react to USB hotplug events
 * Add feature to auto-repeat an experiment run at set intervals
 * intan-rhx: Merge 3.0.4 upstream changes

### Bugfixes:
 * Correctly list all aux data files in EDL manifests
 * Ensure experiment ID and animal ID are always trimmed
 * encodehelper: Never have two threads write to the same metadata file
 * edl: Don't write empty author email if no email is set
 * camera-flir: Fix build with recent versions of the Spinnaker SDK
 * videorecorder: Fix deprecation warning
 * Fix docs generation by ignoring even more code for API docs

### Miscellaneous:
 * Mention the CI package install script in README

Version 0.8.0
-------------
Released: 2021-05-24

### Notes:
 * NEWS file created
 * Project is now known as Syntalos
