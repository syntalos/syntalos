#
# Build definition for EDL Doctor
#

edldoctor_core_hdr = [
    'doctor.h',
    'externaldata.h',
    'repair.h',
    'rhdfile.h',
    'scanreport.h',
    'sglx.h',
    'utils.h',
    'zarrcheck.h',
]

edldoctor_core_src = [
    'doctor.cpp',
    'externaldata.cpp',
    'repair.cpp',
    'rhdfile.cpp',
    'scanreport.cpp',
    'sglx.cpp',
    'utils.cpp',
    'zarrcheck.cpp',
]

edldoctor_core_lib = static_library('edldoctor-core',
    [edldoctor_core_hdr, edldoctor_core_src],
    dependencies: [syntalos_fabric_dep],
    include_directories: [include_directories('../../src')],
)

edldoctor_core_dep = declare_dependency(
    link_with: edldoctor_core_lib,
    dependencies: [syntalos_fabric_dep],
    include_directories: include_directories('.'),
)

edldoctor_moc_hdr = [
    'doctorwindow.h',
]
edldoctor_src = [
    'main.cpp',
    'doctorwindow.cpp',
    '../../src/appstyle.cpp',
]
edldoctor_ui = ['doctorwindow.ui']
edldoctor_res = ['resources.qrc']

edldoctor_moc = qt.compile_moc(
    headers: edldoctor_moc_hdr,
    dependencies: [qt_core_dep, qt_gui_dep],
)
edldoctor_moc += qt.compile_ui(sources: edldoctor_ui)
edldoctor_moc += qt.compile_resources(sources: edldoctor_res)

edldoctor_exe = executable('syntalos-edldoctor',
    [edldoctor_moc_hdr, edldoctor_src, edldoctor_moc],
    dependencies: [
        edldoctor_core_dep,
        qt_gui_dep,
        kfconfigwidgets_dep,
    ],
    include_directories: [include_directories('../../src')],
    install: true,
    install_rpath: sy_libdir
)

subdir('tests')
