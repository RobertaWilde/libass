test_src = files('test.c')

libass_test = executable(
    'libass_test',
    test_src,
    install: false,
    include_directories: incs,
    dependencies: deps + png_deps,
    link_with: libass_for_tools,
)

# Self-contained regression tests for the concurrency, layout-integrity
# and long-session timing guarantees.  These do not need FreeType or a
# system font provider, so they run on minimal build hosts as well.
test_mutex_exe = executable(
    'test_mutex',
    files('test_mutex.c'),
    install: false,
    include_directories: incs,
    dependencies: deps,
    link_with: libass_for_tools,
)
test('mutex', test_mutex_exe)

test_lock_mixed_exe = executable(
    'test_lock_mixed',
    files('test_lock_mixed.c'),
    install: false,
    include_directories: incs,
    dependencies: deps,
    link_with: libass_for_tools,
)
test('lock_mixed', test_lock_mixed_exe)

test_layout_exe = executable(
    'test_layout',
    files('test_layout.c'),
    install: false,
    include_directories: incs,
    dependencies: deps,
)
test('layout', test_layout_exe)

test_timing_exe = executable(
    'test_timing',
    files('test_timing.c'),
    install: false,
    include_directories: incs,
    dependencies: deps,
)
test('timing', test_timing_exe)
