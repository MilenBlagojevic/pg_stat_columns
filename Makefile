MODULE_big = pg_stat_columns
OBJS = pg_stat_columns.o pg_stat_columns_stats.o

EXTENSION = pg_stat_columns
DATA = pg_stat_columns--0.9.sql
PGFILEDESC = "pg_stat_columns - track per-column SELECT, INSERT, and UPDATE statistics"

REGRESS = pg_stat_columns
REGRESS_OPTS = --temp-config=$(CURDIR)/pg_stat_columns.conf

PG_CFLAGS += -Wall -Wextra -Wno-unused-parameter

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
