<p align="center">
  <img src="data/syntalos.svg" width="128" alt="Syntalos logo"/>
</p>

<h1 align="center">Syntalos</h1>

<p align="center">
  Precisely synchronized multi-modal data acquisition and closed-loop interventions for scientific experiments
</p>

<p align="center">
  <a href="https://github.com/syntalos/syntalos/actions/workflows/build-test.yml"><img src="https://github.com/syntalos/syntalos/actions/workflows/build-test.yml/badge.svg" alt="Build Test"/></a>
  <a href="https://cloudsmith.com"><img src="https://img.shields.io/badge/OSS%20hosting%20by-cloudsmith-blue?logo=cloudsmith&style=flat-square" alt="Hosted By: Cloudsmith"/></a>
</p>

Syntalos is a software for timestamp-synchronized parallel data acquisition from diverse data sources,
such as cameras, microendoscopes, Intan/OpenEphys electrophysiology amplifiers or Firmata-based serial interfaces.
Closed-loop interventions can be defined by the user via the built-in Python scripting support.
Syntalos is specifically designed for (neuro)scientific in vivo behavior experiments, but has also been used
in a variety of other scenarios for data acquisition.

[![Syntalos Screenshot](contrib/screenshots/v0.8.4-ui-overview.png "Syntalos")](https://github.com/syntalos/syntalos/tree/master/contrib/screenshots)

Syntalos is built with a set of core principles in mind:
 * **Synchronized timestamps:** All data sources of an experiment are synchronized (within tolerance limits), so data at
   specific points in time can be compared directly. If hardware synchronization is unavailable, a software solution is used.
 * **Nothing blocks:** A data acquisition task must not block a different acquisition or processing task.
 * **Self-describing data:** Data is stored in a fixed directory structure ([Experiment Directory Layout, EDL](https://edl.readthedocs.io/)) with all metadata alongside it.
 * **Sane failure modes:** The software must account for experimenter error (autocorrect bad input, never let a component fail silently, ...).
 * **No silent changes:** Parameters are never auto-adjusted without logging the fact or warning about it.
 * **Linux-native:** Syntalos is written for Linux and makes use of some Linux-specific functionality to increase its
   robustness and performance (a Windows port is likely possible, but would need extensive testing).

## For Users

You can find quick instructions to install Syntalos on various Linux distributions
via our [Quick Install Guide](https://syntalos.org/get/).

We also provide more detailed installation instructions and links to prebuilt packages
[in the Syntalos documentation](https://syntalos.org/docs/setup/install/).
The documentation also contains information how to best use Syntalos.

<a href="https://flathub.org/apps/org.syntalos.syntalos">
<img src="https://flathub.org/assets/badges/flathub-badge-en.png" width="140"/>
</a>

Alternatively, you can install Syntalos directly [from your App-Center](https://flathub.org/apps/org.syntalos.syntalos)
if the Flathub repository is set up on your Linux system.

To make Syntalos work for your experimental setup, you can either create new modules and integration code, or
utilize already existing modules to acquire and transform data without any required coding!
You can find a list of built-in modules [on our website](https://syntalos.org/docs/modules/).

### Modules

Syntalos modules are self-contained entities which can perform arbitrary data acquisition, processing and/or storage tasks.
All modules are supervised and driven by the Syntalos engine and can communicate with each other using data streams.

You can find a list of all currently supported modules as well as their documentation [on our website](https://syntalos.org/docs/modules/).
Be aware that some modules require additional software to run, e.g. camera drivers.

### Citation

If you are using Syntalos for your research, we would be delighted if you would cite our software in your publication!
Please use the following publication in citations:

> Klumpp, M. *et al.* Syntalos: a software for precise synchronization of simultaneous multi-modal data acquisition and closed-loop interventions.
> *Nat Commun* **16**, 708 (2025).

DOI: https://doi.org/10.1038/s41467-025-56081-9

----
## For Developers

This section is for everyone who wants to build Syntalos from source, or wants to change its code
to submit a change, bugfix or new module.

### Dependencies

 * C++23 compatible compiler
   (GCC >= 14 or Clang >= 19. GCC is recommended)
 * Meson (>= 1.4.0)
 * Qt6 (>= 6.4), plus Qt6 Test, OpenGL, SVG, and SerialPort
 * GLib (>= 2.58)
 * [iceoryx2](https://github.com/eclipse-iceoryx/iceoryx2) (>= 0.9.0)
 * Eigen3
 * [TOML++](https://github.com/marzer/tomlplusplus/)
 * OpenCV (>= 4.1)
 * FFmpeg (>= 4.1)
 * GStreamer (>= 1.0)
 * PipeWire
 * KF6 Archive
 * KF6 TextEditor
 * [pybind11](https://github.com/pybind/pybind11)
 * libusb (>= 1.0)
 * [mimalloc](https://github.com/microsoft/mimalloc)
 * ImGui / ImPlot (optional, needed for plotting)

### Quick Build Instructions

We recommend Debian 13 (Trixie) or Ubuntu 26.04 (Resolute Raccoon) to build & run Syntalos,
but any Linux distribution that has a recent enough C++ compiler and Qt version
should work.

Some modules may require additional dependencies on libraries to communicate with hardware devices, or to implement
their respective features.
In case you get a dependency error when running `meson`, install the missing dependency or try to build with less modules enabled.

Before attempting to build Syntalos, ensure all dependencies (and their development files) are installed on your system.
If you are using Debian or Ubuntu, you may choose to locally run the system package installation script that the CI system uses:
`sudo ./tests/ci/install-deps-deb.sh`. *IMPORTANT:* This script runs APT with fsync/sync disabled to speed up package installation,
but this leaves the system vulnerable to data corruption in case of an unexpected power outage or other issues during installation.
If you are concerned by this, please install the packages mentioned in the script file manually.

After installing all dependencies, you should be able to build the software after configuring the build for your platform using Meson:
```sh
mkdir build && cd build
meson setup --buildtype=debugoptimized -Doptimize-native=true ..
ninja
sudo ninja install
```

Modules can be enabled and disabled via the `-Dmodules` flag - refer to `meson_options.txt` for a list of possible,
comma-separated values.

### Contributing

Pull-requests for new modules, bugfixes, or any other changes are very welcome!
Please refer to [CONTRIBUTING.md](CONTRIBUTING.md) for an overview of the codebase and details on how to build,
test, and submit changes.

----
## Sponsors

We are grateful for any support we receive to keep Syntalos running and improving.
If you want to support the project, please consider sponsoring us on GitHub. Paid development
and support is currently available as well.

Our Debian package repository hosting is graciously provided by [Cloudsmith](https://cloudsmith.com).
Cloudsmith is the only fully hosted, cloud-native, universal package management solution, that
enables your organization to create, store and share packages in any format, to any place, with total
confidence.
