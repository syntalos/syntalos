# Build definitions for module: p5sketch

mod_install_dir = join_paths(sy_modules_dir, fs.name(meson.current_source_dir()))

qt_webengine_dep = dependency('qt6', version: '>=6.8', modules: ['WebEngineWidgets', 'WebChannel', 'WebSockets'])

p5sketch_hdr = [
    'p5module.h',
    'sketchsettings.h',
    'mediaaccess.h',
    'webbridge.h',
    'dataconvert.h',
    'framesocket.h',
    'framesocket-proto.h',
    'frameconvert.h',
    'assetmanager.h',
    'schemehandler.h',
    'webwindow.h',
    'stagewindow.h',
]
p5sketch_src = [
    'main.cpp',
    'p5module.cpp',
    'sketchsettings.cpp',
    'mediaaccess.cpp',
    'webbridge.cpp',
    'dataconvert.cpp',
    'framesocket.cpp',
    'assetmanager.cpp',
    'schemehandler.cpp',
    'webwindow.cpp',
    'stagewindow.cpp',
]

p5sketch_moc = qt.compile_moc(
    headers: p5sketch_hdr,
    sources: p5sketch_src,
    dependencies: [qt_webengine_dep],
    extra_args: ['--no-notes'],
)

executable('p5sketch',
    [p5sketch_src, p5sketch_hdr, p5sketch_moc],
    gnu_symbol_visibility: 'hidden',
    dependencies: [
        syntalos_mlink_dep,
        toml_dep,
        opencv_dep,
        qt_core_dep,
        qt_gui_dep,
        qt_net_dep,
        qt_webengine_dep,
    ],
    install: true,
    install_dir: mod_install_dir,
    install_rpath: sy_libdir,
)

p5sketch_data = [
    'module.toml',
    'assets.toml',
    'p5sketch.svg',
]
foreach f : p5sketch_data
    fs.copyfile(f)
endforeach
install_data(p5sketch_data, install_dir: mod_install_dir)

subdir('studio')
subdir('stage')
subdir('tests')
