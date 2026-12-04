# ── http_request_async – development Makefile ─────────────────────────────────
#
# Single entry point for all development operations.
#
# Usage:
#   make              → show this help
#   make init         → create .venv and install Python dev dependencies
#   make test         → run all tests (C++ + Python)
#   make test-native  → C++ unit tests only (fastest, no ESPHome needed)
#   make test-python  → Python schema tests only
#   make lint         → ruff + clang-format check (ESPHome's own configs)
#   make format       → apply ruff + clang-format fixes
#   make compile      → ESPHome compile check (codegen + C++, no flash, warnings fail)
#   make flash        → compile + OTA flash + tail logs  [DEVICE=ip optional]
#   make logs         → tail device logs without flashing  [DEVICE=ip optional]
#   make clean        → remove all build artefacts, incl. ESPHome (keeps .venv)
#   make clean-venv   → remove .venv
#   make rebuild      → clean + test

.DEFAULT_GOAL := help

# bash for `set -o pipefail` in the compile target
SHELL := /bin/bash

# ── Paths ──────────────────────────────────────────────────────────────────────
NATIVE_BUILD   := tests/native/build
ESPHOME_BUILD  := tests/esphome/.esphome
NATIVE_RUNNER  := $(NATIVE_BUILD)/test_runner
NATIVE_CMAKE   := tests/native
ESPHOME_CONFIGS := tests/esphome/test_config.yaml tests/esphome/test_config_tls.yaml tests/esphome/test_config_multi.yaml
ESPHOME_OBJ_DIR = $(ESPHOME_BUILD)/build/*/build/esp-idf/src/CMakeFiles/__idf_src.dir
# YAML: lambda warnings are reported against the config file (#line)
WARNING_SCOPE   := components/http_request_async/|src/main\.cpp:|[^/ ]+\.yaml:
PYTHON_TESTS   := tests/python/
PY_SOURCES     := components/ tests/python/ tools/
CPP_SOURCES    := $(wildcard components/http_request_async/*.h components/http_request_async/*.cpp)

# Hardware test — compile-check + flash target
HW_TEST_CONFIG := tests/esphome/hardware_test.yaml
DEVICE_SECRETS := tests/esphome/secrets.yaml

# Optional: override target device  e.g.  make flash DEVICE=192.168.1.42
DEVICE      ?=
DEVICE_FLAG := $(if $(DEVICE),--device $(DEVICE),)

# Auto-detect available parallelism
NPROC := $(shell nproc 2>/dev/null || sysctl -n hw.logicalcpu 2>/dev/null || echo 4)

# ── Virtual environment ────────────────────────────────────────────────────────
VENV          := .venv
VENV_SENTINEL := $(VENV)/.installed
PYTEST        := $(VENV)/bin/pytest
PYTHON        := $(VENV)/bin/python3
RUFF          := $(VENV)/bin/ruff
CLANG_FORMAT  := $(VENV)/bin/clang-format
ESPHOME       := $(shell test -f $(VENV)/bin/esphome && echo $(VENV)/bin/esphome || echo esphome)

# ── Colours (suppressed when not a terminal) ───────────────────────────────────
ifeq ($(TERM),)
  BOLD :=
  GREEN :=
  RED :=
  YELLOW :=
  RESET :=
else
  BOLD   := $(shell tput bold 2>/dev/null)
  GREEN  := $(shell tput setaf 2 2>/dev/null)
  RED    := $(shell tput setaf 1 2>/dev/null)
  YELLOW := $(shell tput setaf 3 2>/dev/null)
  RESET  := $(shell tput sgr0 2>/dev/null)
endif

# ── Virtualenv setup ──────────────────────────────────────────────────────────

.PHONY: init
init: $(VENV_SENTINEL)  ## Create .venv and install Python dev dependencies (idempotent)

$(VENV_SENTINEL): requirements_test.txt
	@echo "$(BOLD)Setting up Python virtual environment…$(RESET)"
	python3 -m venv $(VENV)
	$(VENV)/bin/pip install --quiet --upgrade pip
	$(VENV)/bin/pip install --quiet -r requirements_test.txt
	@touch $(VENV_SENTINEL)
	@echo "$(GREEN)Virtual environment ready at $(VENV)/$(RESET)"

# ── Top-level targets ─────────────────────────────────────────────────────────

.PHONY: test
test: test-native test-python  ## Run all tests (C++ unit tests + Python schema tests)
	@echo "$(GREEN)$(BOLD)All tests passed.$(RESET)"

.PHONY: test-native
test-native: $(NATIVE_RUNNER)  ## Build and run C++ unit tests (no ESPHome/hardware needed)
	@echo "$(BOLD)── C++ unit tests ──$(RESET)"
	@$(NATIVE_RUNNER) && echo "$(GREEN)C++ tests: PASSED$(RESET)" || \
	  (echo "$(RED)C++ tests: FAILED$(RESET)"; exit 1)

.PHONY: test-python
test-python: $(VENV_SENTINEL)  ## Run Python schema tests (auto-inits venv if needed)
	@echo "$(BOLD)── Python tests ──$(RESET)"
	@$(PYTEST) $(PYTHON_TESTS) -v && echo "$(GREEN)Python tests: PASSED$(RESET)" || \
	  (echo "$(RED)Python tests: FAILED$(RESET)"; exit 1)

.PHONY: lint
lint: $(VENV_SENTINEL)  ## ruff + clang-format check with ESPHome's configs (no changes made)
	@echo "$(BOLD)── Lint ──$(RESET)"
	@$(RUFF) check $(PY_SOURCES) && $(RUFF) format --check $(PY_SOURCES) && \
	  $(CLANG_FORMAT) --dry-run -Werror $(CPP_SOURCES) && echo "$(GREEN)Lint: PASSED$(RESET)" || \
	  (echo "$(RED)Lint: FAILED — run: make format$(RESET)"; exit 1)

.PHONY: format
format: $(VENV_SENTINEL)  ## Apply ruff fixes + formatting and clang-format in place
	@$(RUFF) check --fix $(PY_SOURCES); $(RUFF) format $(PY_SOURCES)
	@$(CLANG_FORMAT) -i $(CPP_SOURCES)

# Objects are deleted first: a cached object emits no warnings
define esphome_checked_compile
	@mkdir -p $(ESPHOME_BUILD)
	@set -o pipefail; for cfg in $(1); do \
	  log=$(ESPHOME_BUILD)/$$(basename $$cfg .yaml).log; \
	  echo "$(BOLD)── $$cfg ──$(RESET)"; \
	  rm -rf $(ESPHOME_OBJ_DIR)/esphome/components/http_request_async $(ESPHOME_OBJ_DIR)/main.cpp.obj; \
	  $(ESPHOME) compile $$cfg 2>&1 | tee $$log || \
	    { echo "$(RED)Compilation: FAILED ($$cfg)$(RESET)"; exit 1; }; \
	  if grep "warning:" $$log | grep -E "$(WARNING_SCOPE)"; then \
	    echo "$(RED)Compilation: FAILED — warnings above ($$cfg, full log: $$log)$(RESET)"; exit 1; \
	  fi; \
	  if sed 's/\x1b\[[0-9;]*m//g' $$log | grep '^WARNING '; then \
	    echo "$(RED)Compilation: FAILED — ESPHome config warnings above ($$cfg)$(RESET)"; exit 1; \
	  fi; \
	done
endef

.PHONY: compile
compile: $(VENV_SENTINEL)  ## ESPHome compile check — codegen + C++ compile, no flash, warnings are errors
	@echo "$(BOLD)── ESPHome compilation check ──$(RESET)"
	$(call esphome_checked_compile,$(ESPHOME_CONFIGS))
	@echo "$(GREEN)Compilation: PASSED — $(words $(ESPHOME_CONFIGS)) config(s), no warnings$(RESET)"

# ── Hardware test targets ─────────────────────────────────────────────────────
#
# tests/esphome/hardware_test.yaml is a self-running test suite.
# All 16 tests fire automatically on boot — no HA or dashboard required.
#
# Setup:
#   1. python3 tools/test_server.py        (on your dev machine, port 8765)
#   2. cp tests/esphome/secrets.yaml.example tests/esphome/secrets.yaml
#      Fill in wifi_ssid, wifi_password, api_key, test_server.

.PHONY: _check-secrets
_check-secrets:
	@test -f $(DEVICE_SECRETS) || ( \
	  echo "$(RED)Missing: $(DEVICE_SECRETS)$(RESET)"; \
	  echo "  cp tests/esphome/secrets.yaml.example tests/esphome/secrets.yaml"; \
	  echo "  # fill in wifi_ssid, wifi_password, api_key"; \
	  exit 1 )

.PHONY: flash
flash: $(VENV_SENTINEL) _check-secrets  ## Compile (warnings are errors) + OTA flash + tail logs  [DEVICE=ip optional]
	$(call esphome_checked_compile,$(HW_TEST_CONFIG))
	@$(ESPHOME) run $(HW_TEST_CONFIG) $(DEVICE_FLAG)

.PHONY: logs
logs: $(VENV_SENTINEL)  ## Tail device logs without flashing  [DEVICE=ip optional]
	@$(ESPHOME) logs $(HW_TEST_CONFIG) $(DEVICE_FLAG)

# ── Build ─────────────────────────────────────────────────────────────────────

.PHONY: build-native
build-native: $(NATIVE_RUNNER)  ## Build C++ tests without running them

$(NATIVE_BUILD)/CMakeCache.txt:
	@echo "$(BOLD)Configuring native tests…$(RESET)"
	@cmake -B $(NATIVE_BUILD) $(NATIVE_CMAKE) \
	    -DCMAKE_BUILD_TYPE=Debug 2>&1 | grep -v "^--" || true

$(NATIVE_RUNNER): $(NATIVE_BUILD)/CMakeCache.txt \
                  $(NATIVE_CMAKE)/main.cpp \
                  $(NATIVE_CMAKE)/idf_http_mock.cpp \
                  components/http_request_async/http_request_async.h \
                  components/http_request_async/http_request_async_idf.cpp
	@echo "$(BOLD)Building native tests ($(NPROC) jobs)…$(RESET)"
	@cmake --build $(NATIVE_BUILD) -j$(NPROC) 2>&1 | grep -E "error:|warning:|Linking|Built" || true

# ── Maintenance ───────────────────────────────────────────────────────────────

.PHONY: clean
clean:  ## Remove ALL build artefacts incl. the ESPHome build tree (keeps .venv)
	@echo "Cleaning build artefacts…"
	@rm -rf $(NATIVE_BUILD)
	@rm -rf $(ESPHOME_BUILD)
	@rm -rf .pytest_cache
	@find . -name "__pycache__" -type d -not -path "./.venv/*" -exec rm -rf {} + 2>/dev/null; true
	@find . -name "*.pyc" -not -path "./.venv/*" -delete 2>/dev/null; true
	@echo "Done.  The next 'make compile' or 'make flash' rebuilds the ESPHome"
	@echo "tree from scratch — around a minute per config on a fast multi-core"
	@echo "machine. The toolchain in ~/.platformio is untouched."
	@echo "(Run 'make clean-venv' to also remove the virtual environment.)"

.PHONY: upgrade
upgrade: $(VENV_SENTINEL)  ## Upgrade all Python deps to latest (run after each ESPHome monthly release)
	@echo "$(BOLD)Upgrading Python dependencies to latest…$(RESET)"
	@$(VENV)/bin/pip install --quiet --upgrade -r requirements_test.txt
	@touch $(VENV_SENTINEL)
	@echo "$(GREEN)Upgraded.$(RESET)  Now run: make test && make compile"

.PHONY: clean-venv
clean-venv:  ## Remove .venv (forces fresh install on next make init / test-python)
	@echo "Removing virtual environment…"
	@rm -rf $(VENV)
	@echo "Done.  Run 'make init' to recreate."

.PHONY: rebuild
rebuild: clean test  ## Clean then run all tests

# ── Developer helpers ─────────────────────────────────────────────────────────

.PHONY: check-deps
check-deps:  ## Check that required tools are installed
	@echo "Checking dependencies…"
	@command -v cmake    >/dev/null 2>&1 && echo "  cmake:        $(GREEN)OK$(RESET)"     || echo "  cmake:        $(RED)MISSING$(RESET)"
	@command -v g++      >/dev/null 2>&1 && echo "  g++:          $(GREEN)OK$(RESET)"     || echo "  g++:          $(RED)MISSING$(RESET)"
	@command -v python3  >/dev/null 2>&1 && echo "  python3:      $(GREEN)OK$(RESET)"     || echo "  python3:      $(RED)MISSING$(RESET)"
	@test -f $(VENV_SENTINEL)            && echo "  .venv:        $(GREEN)ready$(RESET)"  || echo "  .venv:        $(YELLOW)not initialised — run: make init$(RESET)"
	@test -f $(VENV)/bin/pytest          && echo "  pytest:       $(GREEN)OK (venv)$(RESET)" || \
	  (command -v pytest >/dev/null 2>&1 && echo "  pytest:       $(YELLOW)OK (system — prefer: make init)$(RESET)" || echo "  pytest:       $(RED)MISSING — run: make init$(RESET)")
	@test -f $(VENV)/bin/esphome         && echo "  esphome:      $(GREEN)OK (venv)$(RESET)" || \
	  (command -v esphome>/dev/null 2>&1 && echo "  esphome:      $(YELLOW)OK (system — prefer: make init)$(RESET)" || echo "  esphome:      $(YELLOW)not found — run: make init$(RESET)")

# ── Help ──────────────────────────────────────────────────────────────────────

.PHONY: help
help:  ## Show this help
	@echo "$(BOLD)http_request_async — development targets$(RESET)"
	@echo ""
	@grep -E '^[a-z][a-z_-]*:.*##' $(MAKEFILE_LIST) | \
	  awk 'BEGIN{FS=":.*##"} {printf "  $(BOLD)%-16s$(RESET) %s\n", $$1, $$2}'
	@echo ""
	@echo "$(BOLD)Quickstart:$(RESET)"
	@echo "  make init          create .venv + install all Python deps (run once)"
	@echo "  make upgrade       pull latest ESPHome after a monthly release"
	@echo "  make check-deps    verify all tools are installed"
	@echo "  make test          run C++ + Python tests"
	@echo "  make lint          ruff + clang-format check"
	@echo "  make compile       full ESPHome compilation check (~3 min)"
	@echo ""
	@echo "$(BOLD)Hardware testing (Tier 4):$(RESET)"
	@echo "  python3 tools/test_server.py   (on your dev machine)"
	@echo "  cp tests/esphome/secrets.yaml.example tests/esphome/secrets.yaml"
	@echo "  # fill in wifi credentials + test_server (LAN IP:8765)"
	@echo "  make flash         compile + OTA flash + tail logs"
	@echo "  make logs          tail logs from the running device"
