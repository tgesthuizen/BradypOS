add_library(
  l4
  STATIC
  bootinfo.c
  ipc.c
  irq.c
  schedule.c
  space.c
  thread.c
  utcb.c
)
target_link_libraries(
  l4
  PUBLIC
  l4_common
  # l4/ipc.h includes <string.h> for the memcpy-based typed-item helpers,
  # so consumers of l4 need the freestanding libstring headers too.
  libstring
)
target_compile_options(
  l4
  PRIVATE
  -ffunction-sections
)
