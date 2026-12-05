# Tests for the p5sketch module

p5_test_env = environment()
p5_test_env.set('QT_QPA_PLATFORM', 'offscreen')

test_p5sketch_moc_src = ['test-p5sketch.cpp']
test_p5sketch_moc = qt.compile_moc(sources: test_p5sketch_moc_src)
test_p5sketch_exe = executable('test-p5sketch',
    [
        test_p5sketch_moc_src,
        test_p5sketch_moc,
        '../sketchsettings.cpp',
        '../mediaaccess.cpp',
        '../dataconvert.cpp',
    ],
    include_directories: [include_directories('..')],
    dependencies: [
        syntalos_datactl_dep,
        qt_core_dep,
        qt_test_dep,
        opencv_dep,
    ]
)
test('sy-test-p5sketch',
    test_p5sketch_exe,
    env: p5_test_env,
    is_parallel: true,
)
