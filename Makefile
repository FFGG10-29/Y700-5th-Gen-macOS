# SPDX-License-Identifier: BSD-2-Clause-Patent
.PHONY: check lint test

check:
	@bash tools/check-repo.sh

lint:
	@bash tools/check-repo.sh --quick

test:
	@bash tools/check-repo.sh --tests-only
