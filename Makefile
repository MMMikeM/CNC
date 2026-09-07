# StrongHold CNC (grblHAL on BTT Scylla). `make help` lists targets.
# PORT=/dev/cu.usbmodemNNN overrides serial port autodetection.

SHELL    := /bin/bash
FW       := grblhal/firmware
TOOLS    := $(CURDIR)/tools
SEND     := cd $(TOOLS) && go run ./cmd/grblhal-send $(if $(PORT),-port $(PORT))
FETCH    := cd $(TOOLS) && go run ./cmd/fetch-upstream -dir $(CURDIR)/$(FW)
UPSTREAM := dresco/STM32H7xx

.DEFAULT_GOAL := help

.PHONY: help
help: ## list targets
	@awk 'BEGIN{FS=":.*## "} /^[a-z][a-z0-9_-]*:.*## /{printf "  %-18s %s\n", $$1, $$2}' $(MAKEFILE_LIST)

.PHONY: firmware
firmware: ## build the grblHAL firmware from the pinned upstream
	bash $(FW)/build.sh

.PHONY: firmware-rebuild
firmware-rebuild: ## re-unpack the upstream sources, then build
	bash $(FW)/build.sh -clean

.PHONY: upstream
upstream: ## repin upstream: make upstream SHA=<commit>  (rewrites upstream.lock)
	@test -n "$(SHA)" || { echo "usage: make upstream SHA=<commit>"; exit 1; }
	$(FETCH) -resolve $(UPSTREAM)@$(SHA)

.PHONY: flash
flash: ## copy firmware.bin to an SD card: make flash SD=/Volumes/<card>
	@test -n "$(SD)" || { echo "usage: make flash SD=/Volumes/<card>"; exit 1; }
	@test -f $(FW)/out/firmware.bin || { echo "no $(FW)/out/firmware.bin, run make firmware"; exit 1; }
	cp $(FW)/out/firmware.bin "$(SD)/firmware.bin"
	cat $(FW)/out/firmware.txt
	diskutil unmount "$(SD)"

.PHONY: clean
clean: ## delete firmware build tree, tarball cache and outputs
	rm -rf $(FW)/build $(FW)/out

.PHONY: info
info: ## board identity, plugins and claimed pins
	$(SEND) -cmd '$$I' -cmd '$$pins'

.PHONY: settings
settings: ## stream grblhal/settings.txt to the board
	$(SEND) $(CURDIR)/grblhal/settings.txt

.PHONY: dump
dump: ## print the board's current settings
	$(SEND) -cmd '$$$$'

.PHONY: settings-reset
settings-reset: ## reset the board to grblHAL defaults ($RST=*), then re-stream settings.txt
	$(SEND) -cmd '$$RST=*'
	$(MAKE) settings

.PHONY: cmd
cmd: ## send one command: make cmd CMD='$H'
	@test -n '$(value CMD)' || { echo "usage: make cmd CMD='\$$H'"; exit 1; }
	$(SEND) -cmd '$(value CMD)'

.PHONY: send
send: ## stream a file: make send FILE=grblhal/macros/warmup.nc
	@test -n "$(FILE)" || { echo "usage: make send FILE=<path>"; exit 1; }
	$(SEND) $(abspath $(FILE))

.PHONY: warmup
warmup: ## run the spindle warm-up macro
	$(SEND) $(CURDIR)/grblhal/macros/warmup.nc

.PHONY: modbus
modbus: ## RS485 statistics from the board
	$(SEND) -cmd '$$MODBUSSTATS'

.PHONY: check
check: ## vet and compile the Go tools, syntax-check build.sh
	cd $(TOOLS) && test -z "$$(gofmt -l .)" && go vet ./... && go build -o /dev/null ./...
	bash -n $(FW)/build.sh
