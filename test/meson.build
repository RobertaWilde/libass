test_src = files('test.c')

libass_test = executable(
    'libass_test',
    test_src,
    install: false,
    include_directories: incs,
    dependencies: deps + png_deps,
    link_with: libass_for_tools,
)

font1 = files('../compare/test/font1.ttf')[0]
font2 = files('../compare/test/font2.otf')[0]

fallback_test = executable(
    'font_fallback_test',
    files('font_fallback_test.c'),
    install: false,
    c_args: [
        '-DTEST_FONT1="@0@"'.format(font1.full_path()),
        '-DTEST_FONT2="@0@"'.format(font2.full_path()),
    ],
    include_directories: incs,
    dependencies: deps,
    link_with: libass_for_tools,
)

test('font-fallback', fallback_test)
