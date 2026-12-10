test_src = files('test.c')
diag_test_src = files('diag_test.c')

libass_test = executable(
    'libass_test',
    test_src,
    install: false,
    include_directories: incs,
    dependencies: deps + png_deps,
    link_with: libass_for_tools,
)

diag_test = executable(
    'diag_test',
    diag_test_src,
    install: false,
    include_directories: incs,
    dependencies: deps,
    link_with: libass_for_tools,
)

test('diag', diag_test)
