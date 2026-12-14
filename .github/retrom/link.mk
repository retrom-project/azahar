# Extend the upstream linker recipe, keeping the core and bridge compilation owned by this fork.
COMMA := ,
LDFLAGS := $(filter-out --no-heap-copy,$(LDFLAGS))
LDFLAGS := $(subst -s EXPORTED_FUNCTIONS=",-s EXPORTED_FUNCTIONS="_retrom_async_ops_pending$(COMMA),$(LDFLAGS))
LDFLAGS += -s ENVIRONMENT=web,worker,node -s ERROR_ON_UNDEFINED_SYMBOLS=1 -s ASYNCIFY_STACK_SIZE=65536 -s ASYNCIFY_IMPORTS=wasi_snapshot_preview1.fd_read,wasi_snapshot_preview1.fd_pread -Wl,--wrap=retro_load_game -Wl,--wrap=retro_unserialize
RARCH_OBJ += /work/.cache/content-load.o
