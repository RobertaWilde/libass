test_src = files('test.c')

libass_test = executable(
    'libass_test',
    test_src,
    install: false,
    include_directories: incs,
    dependencies: deps + png_deps,
    link_with: libass_for_tools,
)

if host_machine.system() == 'windows'
    test_dependencies = deps
else
    test_dependencies = deps + [dependency('threads')]
endif

timeline_test = executable(
    'timeline_test',
    files('timeline_test.c'),
    install: false,
    include_directories: incs,
    dependencies: test_dependencies,
    link_with: libass_for_tools,
)

test('timeline', timeline_test)
