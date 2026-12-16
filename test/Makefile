# Host tests: `make -C test`
#
# No ESP-IDF, no framework, no download -- one compiler and a Makefile, so
# the tests run before anything has been fetched. Building them through the
# firmware's CMake would also run its build-number target and bump the counter.

.DEFAULT_GOAL := all

CC      ?= cc
CFLAGS  ?= -std=gnu11 -g -O1
WARN     = -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
INC      = -I. -Ifakes -I../main -Ivendor/cjson
LDLIBS   = -lm
BUILD    = build

# One binary per suite. A suite #includes the .c file under test, so two suites
# must never be linked together.
SUITES = test_modbus_rtu test_webauth test_deye_ctrl test_nvs_store test_sls_guard \
         test_dns_hijack test_eff_sweep test_em_cfg test_price_feed test_pv_forecast \
         test_load_profile test_fronius_storage test_em_planner test_bat_lock test_sunspec_mppt test_deye_force \
         test_energy_ctr test_em_hist test_bat_cost test_em_loss test_load_weather test_em_byd_plan test_mb_grid test_mb_trace

OBJ_COMMON = $(BUILD)/harness.o $(BUILD)/fakes/fakes.o
OBJ_HTTP   = $(BUILD)/fakes/fakes_http.o
OBJ_RTU    = $(BUILD)/fakes/fakes_rtu.o
OBJ_NVS    = $(BUILD)/fakes/fakes_nvs.o
# cJSON from ESP-IDF (MIT, test/vendor/cjson) for the suites that parse JSON.
# Built without our warning set: it is not our code.
OBJ_CJSON  = $(BUILD)/vendor/cjson/cJSON.o
$(OBJ_CJSON): vendor/cjson/cJSON.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ivendor/cjson -c -o $@ $<

BINS = $(addprefix $(BUILD)/,$(SUITES))

.PHONY: all run clean
all: run

# -MMD -MP writes a .d file listing every header AND every .c pulled in with
# #include. Without it make never sees that ../main/modbus_rtu.c changed --
# the suite would happily re-run a stale binary and report all green over a
# broken firmware. That happened once during development; hence this comment.
$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INC) -MMD -MP -c -o $@ $<

$(BUILD)/test_modbus_rtu: $(BUILD)/test_modbus_rtu.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/test_webauth: $(BUILD)/test_webauth.o $(OBJ_COMMON) $(OBJ_HTTP)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/test_deye_ctrl: $(BUILD)/test_deye_ctrl.o $(OBJ_COMMON) $(OBJ_RTU)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# eff_sweep brings its own deye_ctrl and live-value fakes (in the suite).
$(BUILD)/test_eff_sweep: $(BUILD)/test_eff_sweep.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# Energy manager suites. Each brings its own fakes for the modules it calls
# (https_get, modbus_tcp status, ...) inside the suite file.
$(BUILD)/test_price_feed: $(BUILD)/test_price_feed.o $(OBJ_COMMON) $(OBJ_CJSON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_pv_forecast: $(BUILD)/test_pv_forecast.o $(OBJ_COMMON) $(OBJ_CJSON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_load_profile: $(BUILD)/test_load_profile.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_em_planner: $(BUILD)/test_em_planner.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_fronius_storage: $(BUILD)/test_fronius_storage.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_bat_lock: $(BUILD)/test_bat_lock.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_sunspec_mppt: $(BUILD)/test_sunspec_mppt.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_deye_force: $(BUILD)/test_deye_force.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_energy_ctr: $(BUILD)/test_energy_ctr.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_mb_grid: $(BUILD)/test_mb_grid.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_mb_trace: $(BUILD)/test_mb_trace.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_em_byd_plan: $(BUILD)/test_em_byd_plan.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_load_weather: $(BUILD)/test_load_weather.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_em_loss: $(BUILD)/test_em_loss.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_bat_cost: $(BUILD)/test_bat_cost.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_em_hist: $(BUILD)/test_em_hist.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(BUILD)/test_em_cfg: $(BUILD)/test_em_cfg.o $(OBJ_COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# sls_guard is a pure header: no fakes at all, not even a clock.
$(BUILD)/test_sls_guard: $(BUILD)/test_sls_guard.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# dns_hijack is a pure header too: a parser and a byte layout, nothing else.
$(BUILD)/test_dns_hijack: $(BUILD)/test_dns_hijack.o $(BUILD)/harness.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# nvs_store brings its own NVS fake and needs none of the others.
$(BUILD)/test_nvs_store: $(BUILD)/test_nvs_store.o $(BUILD)/harness.o $(OBJ_NVS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

run: $(BINS)
	@echo "Host-Tests:"
	@fail=0; for b in $(BINS); do ./$$b || fail=1; done; \
	 if [ $$fail -eq 0 ]; then echo "  alle Suiten bestanden"; else \
	 echo "  FEHLGESCHLAGEN"; exit 1; fi

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
