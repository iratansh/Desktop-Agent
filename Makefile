# Thin wrapper around CMake. CMakeLists.txt is the source of truth for sources
# and dependencies; 
#
#   make                    build (Debug)
#   make BUILD_TYPE=Release build optimized
#   make test               build and run the unit tests
#   make run ARGS='"put screenshots in a Screenshots folder" --dry-run'
#   make docker-build       build the container image
#   make docker-run ARGS='--dry-run'

BUILD_DIR  ?= build
BUILD_TYPE ?= Debug
JOBS       ?= $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)
ROOT       ?= $(HOME)/Desktop
ARGS       ?=

BIN   := $(BUILD_DIR)/desktop-agent
IMAGE ?= desktop-agent

.DEFAULT_GOAL := build
.PHONY: build configure test run clean docker-build docker-run help gcp-setup gcp-status gcp-probe gcp-teardown

help:
	@grep -E '^#   make' Makefile | sed 's/^#   //'

configure:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)

build: configure
	cmake --build $(BUILD_DIR) --parallel $(JOBS)

test: build
	ctest --test-dir $(BUILD_DIR) --output-on-failure

# Loads .env (if present) so GOOGLE_CLOUD_PROJECT etc. are set.
# Pass the goal and flags through ARGS. ROOT is the folder to organize.
run: build
	@set -a; [ ! -f .env ] || . ./.env; set +a; \
	$(BIN) --root "$(ROOT)" $(ARGS)

clean:
	rm -rf $(BUILD_DIR)

# ---- Docker ------------------------------------------------------------------
# The container only sees the folder you mount (ROOT -> /data). It has no gcloud,
# so a short-lived access token is passed in from your host instead.
# Journals live in a named volume so `--undo` still works between runs.

docker-build:
	docker build -t $(IMAGE) .

docker-run:
	@set -a; [ ! -f .env ] || . ./.env; set +a; \
	docker run --rm -it \
	  -e GOOGLE_CLOUD_PROJECT -e GOOGLE_CLOUD_LOCATION -e VERTEX_MODEL \
	  -e VERTEX_ACCESS_TOKEN="$${VERTEX_ACCESS_TOKEN:-$$(gcloud auth application-default print-access-token)}" \
	  -v "$(ROOT)":/data \
	  -v desktop-agent-journals:/home/ubuntu/.desktop-agent \
	  $(IMAGE) $(ARGS)

# ---- Google Cloud ------------------------------------------------------------
# One dedicated project + billing link + Vertex AI API, using your own gcloud
# login (no keys). Add DA_DRY_RUN=1 to preview any of these without changing anything.

gcp-setup:
	./infra/gcp.sh setup

gcp-status:
	./infra/gcp.sh status

gcp-probe:
	./infra/gcp.sh probe

gcp-teardown:
	./infra/gcp.sh teardown
