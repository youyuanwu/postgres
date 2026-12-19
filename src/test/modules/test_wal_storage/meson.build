test_wal_storage_sources = files('test_wal_storage.c')

if host_system == 'windows'
  test_wal_storage_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_wal_storage',
    '--FILEDESC', 'test_wal_storage - test primary WAL storage callbacks',])
endif

test_wal_storage = shared_module('test_wal_storage',
  test_wal_storage_sources,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_wal_storage

tests += {
  'name': 'test_wal_storage',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'tests': [
      't/001_provider.pl',
    ],
  },
}
