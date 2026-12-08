# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

# The contract and engine tests link the pure core only -- no ncurses,
# no Hurd libraries, no TTY: they run on any POSIX system, Hurd or
# not.  test_posix.sh drives the really mounted translator and skips
# (exit 77) when /inference is absent.  test_cli.sh needs only the
# built binary.
TESTS = test_cli.sh test_client.sh test_contract test_fs test_client test_posix.sh test_train.sh test_train_e2e.sh test_eval.sh test_eval_e2e.sh test_promote.sh test_promote_e2e.sh test_release.sh test_deploy_canary.sh test_promote_fleet.sh test_rollback_fleet.sh test_proposals.sh test_security.sh test_dc_cli.sh
check_PROGRAMS = test_contract test_fs test_client

test_contract_SOURCES = test_contract.c
test_contract_LDADD = $(top_builddir)/src/libinfcore.a -lm
test_contract_CPPFLAGS = -I$(top_srcdir)/include

test_fs_SOURCES = test_fs.c
test_fs_LDADD = $(top_builddir)/src/libinfcore.a -lm
test_fs_CPPFLAGS = -I$(top_srcdir)/include

test_client_SOURCES = test_client.c
test_client_LDADD = $(top_builddir)/src/libinfcore.a -lm
test_client_CPPFLAGS = -I$(top_srcdir)/include

EXTRA_DIST = test_cli.sh test_client.sh test_posix.sh ptyrun.c test_dc_cli.sh
