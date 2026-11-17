# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# Thin make adapter for the acceptance suite.  Lane logic lives in run.sh so
# CI, a developer shell and the video harness all execute the same code.
.PHONY: fast live nightly all list

fast:
	@bash run.sh --lane fast

live:
	@bash run.sh --lane live

nightly:
	@bash run.sh --lane nightly

all: nightly

list:
	@bash run.sh --list --lane nightly
