# Build definitions for module: weft-io

# Wire protocol & framing codec, vendored from the Pico firmware repository
# (https://github.com/syntalos/weft, see protocol/README.md)
weft_proto_dir = 'protocol'
weft_proto_dep = declare_dependency(
    include_directories: include_directories(weft_proto_dir),
    sources: files(weft_proto_dir / 'weft_frame.c'),
)

module_hdr = [
    'weftiomodule.h',
    'weftdevice.h',
    'weftclocksync.h',
]
module_moc_hdr = [
    'weftsettingsdialog.h',
]

module_src = [
    'weftsettingsdialog.cpp',
    'weftdevice.cpp',
    'weftclocksync.cpp',
]
module_moc_src = [
    'weftiomodule.cpp'
]

qt_serialport_dep = dependency('qt6', modules: ['SerialPort'])
module_deps = [qt_serialport_dep, weft_proto_dep]

module_data = [
    'weft-io.svg',
]

install_data('70-syntalos-weft.rules',
    install_dir: join_paths(udevdir, 'rules.d')
)

#
# Generic module setup
#
module_name = fs.name(meson.current_source_dir()).to_lower().underscorify().replace('_', '-')
mod_install_dir = join_paths(sy_modules_dir, fs.name(meson.current_source_dir()))

module_moc = []
if module_moc_hdr.length() != 0 or module_moc_src.length() != 0
    module_moc += qt.compile_moc(
        headers: module_moc_hdr,
        sources: module_moc_src,
        dependencies: module_deps,
        extra_args: ['--no-notes'],
    )
endif
if module_ui.length() != 0
    module_moc += qt.compile_ui(sources: module_ui)
endif
mod = shared_module(module_name,
    [module_hdr, module_moc_hdr,
     module_src, module_moc_src,
     module_moc],
    name_prefix: '',
    dependencies: [syntalos_fabric_dep,
                   module_deps],
    cpp_args: module_args,
    install: true,
    install_dir: mod_install_dir,
    install_rpath: sy_libdir,
)

mod_data = configuration_data()
mod_data.set('lib_name', fs.name(mod.full_path()))
configure_file(
    input: module_lib_def_tmpl,
    output: 'module.toml',
    configuration: mod_data,
    install: true,
    install_dir: mod_install_dir
)
install_data(
    module_data,
    install_dir: mod_install_dir,
    preserve_path: true
)
foreach fname : module_data
    fs.copyfile(fname)
endforeach
module_hdr = []
module_src = []
module_moc_hdr = []
module_moc_src = []
module_ui = []
module_deps = []
module_args = []
