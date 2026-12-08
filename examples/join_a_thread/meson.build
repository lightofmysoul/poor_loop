threads = dependency('threads')
cc = meson.get_compiler('c')

# pthread_gettid_np() needs glibc 2.42
if cc.has_header_symbol('sys/pidfd.h', 'PIDFD_THREAD') and cc.has_function(
  'pthread_gettid_np',
  prefix: '#define _GNU_SOURCE\n#include <pthread.h>',
  dependencies: threads,
)
  executable(
    'pidfd_with_poor_op',
    'pidfd_with_poor_op.c',
    dependencies: [poor_loop_dep, threads],
  )
endif
