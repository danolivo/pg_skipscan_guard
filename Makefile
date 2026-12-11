MODULE_big = pg_skipscan_guard
OBJS = pg_skipscan_guard.o
PGFILEDESC = "pg_skipscan_guard - startup cost guard for ordered btree skip scans"

REGRESS = skipscan_guard

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
