
#
# Unit tests for EDL Doctor
#
test_edldoctor_moc_src = ['test-edldoctor.cpp']
test_edldoctor_moc = qt.compile_moc(sources: test_edldoctor_moc_src)
test_edldoctor_exe = executable('test-edldoctor',
    [test_edldoctor_moc_src, test_edldoctor_moc],
    dependencies: [
        edldoctor_core_dep,
        qt_test_dep,
    ]
)
test('sy-test-edldoctor',
     test_edldoctor_exe,
     env: test_env,
     is_parallel: true,
)
