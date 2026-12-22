# Replay of a recorded day with other settings, on the computer.
# Needs a C compiler and make, nothing else. See README.md.
#
#   make            build/replay
#   make test       run it on the synthetic days in testdata/ and compare
#                   with the expected numbers (testdata/*.erwartet, each
#                   derived by hand in its comment lines), then check what
#                   the text for the reader says about the device's line

CC      ?= cc
CFLAGS  ?= -std=gnu11 -g -O2
# -ffp-contract=off: no fused multiply-add, so the numbers are the same on
# x86 and arm (the test compares to 2-3 decimals; the planner's greedy picks
# between near-equal moves).
WARN     = -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-missing-field-initializers
INC      = -Ishim -I../../main
B        = build
T        = testdata
M        = ../../main

all: $(B)/replay

# replay.c #includes the planner (main/em_planner.c) itself, as the host
# tests do: the plan and the simulation are the firmware's own code. From
# em_savings.h comes the limit below which a quarter hour counts as measured
# incompletely, so that the device's table and this tool mean the same ones.
$(B)/replay: replay.c $(M)/em_planner.c $(M)/em_planner.h $(M)/em_cfg.h $(M)/em_types.h $(M)/em_savings.h shim/esp_err.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -ffp-contract=off $(WARN) $(INC) -o $@ replay.c -lm

# What each case is run with.
DAY          = --tag 2026-06-02 --basis $(T)/haus.ini
A_flach      = --csv $(T)/flach.csv $(DAY) --a soc_min_pct=10 --b soc_min_pct=40
A_zweipreis  = --csv $(T)/zweipreis.csv $(DAY) --a mode=aus --b mode=automatik
A_semikolon  = --csv $(T)/zweipreis_semikolon.csv $(DAY) --a mode=aus --b mode=automatik
A_luecken    = --csv $(T)/luecken.csv $(DAY)
A_gemessen   = --csv $(T)/gemessen.csv $(DAY) --a mode=aus
A_wechsel    = --csv $(T)/wechsel.csv $(DAY) --a mode=aus
A_wechselalt = --csv $(T)/wechsel_alt.csv $(DAY) --a mode=aus
A_gemischt   = --csv $(T)/gemischt.csv $(DAY) --a mode=aus --start-soc 10

# The numbers of a case: run with --zahlen, compare with the expected file
# line by line (lines starting with # in the expected file are comments).
define CASE
	@$(B)/replay --zahlen $(2) > $(B)/$(1).out 2> $(B)/$(1).err; echo "exit=$$?" >> $(B)/$(1).out
	@grep -v '^#' $(T)/$(1).erwartet | diff -u - $(B)/$(1).out \
	  && echo "ok   $(1)" || { echo "FAIL $(1)"; cat $(B)/$(1).err; exit 1; }
endef

# The text of a case as the operator reads it (no --zahlen), and what it has
# to say or must not say. A number can be right and the line still mislead:
# whether the device's line is measured or an approximation is said in words.
# (No commas in a phrase: they would split make's arguments. LC_ALL=C: the
# umlauts are compared as the bytes they are, whatever the locale.)
define TEXT
	@$(B)/replay $(2) > $(B)/$(1).txt 2> $(B)/$(1).txt.err \
	  || { echo "FAIL $(1): Lauf ohne --zahlen endet mit Fehler"; cat $(B)/$(1).txt.err; exit 1; }
endef
define SAGT
	@LC_ALL=C grep -qF -- '$(2)' $(B)/$(1).txt \
	  && echo "ok   $(1): sagt \"$(2)\"" || { echo "FAIL $(1): es fehlt \"$(2)\""; exit 1; }
endef
define SAGT_NICHT
	@if LC_ALL=C grep -qF -- '$(2)' $(B)/$(1).txt; \
	  then echo "FAIL $(1): \"$(2)\" steht in der Ausgabe"; exit 1; \
	  else echo "ok   $(1): sagt nirgends \"$(2)\""; fi
endef

test: $(B)/replay
	$(call CASE,flach,$(A_flach))
	$(call CASE,zweipreis,$(A_zweipreis))
	$(call CASE,semikolon,$(A_semikolon))
	$(call CASE,luecken,$(A_luecken))
	$(call CASE,gemessen,$(A_gemessen))
	$(call CASE,wechsel,$(A_wechsel))
	$(call CASE,wechsel_alt,$(A_wechselalt))
	$(call CASE,gemischt,$(A_gemischt))
	$(call TEXT,wechsel,$(A_wechsel))
	$(call SAGT,wechsel,Gemessen: Bezug und Einspeisung sind in jeder dieser Viertelstunden getrennt gezählt)
	$(call SAGT,wechsel,Kosten abzüglich Erlös von 0.0 ct statt 5.5 ct)
	$(call SAGT_NICHT,wechsel,NÄHERUNG)
	$(call TEXT,wechsel_alt,$(A_wechselalt))
	$(call SAGT,wechsel_alt,= 0.00 EUR   << NÄHERUNG)
	$(call SAGT,wechsel_alt,NÄHERUNG: In 96 von 96 Viertelstunden stehen Bezug und Einspeisung nicht getrennt in der Datei)
	$(call SAGT,wechsel_alt,älterer Export: die Spalten netz_bezug_wh und netz_einspeisung_wh fehlen)
	$(call SAGT,wechsel_alt,Dort gilt die mittlere Netzleistung x 15 min)
	$(call SAGT_NICHT,wechsel_alt,Zum Vergleich)
	$(call TEXT,gemischt,$(A_gemischt))
	$(call SAGT,gemischt,= 4.97 EUR   << NÄHERUNG)
	$(call SAGT,gemischt,Gezählt sind 94 von 96 Viertelstunden)
	$(call SAGT,gemischt,1 ohne Netzwert)
	$(call SAGT,gemischt,1 ohne Preis)
	$(call SAGT,gemischt,NÄHERUNG: In 48 von 94 Viertelstunden stehen Bezug und Einspeisung nicht getrennt in der Datei)
	$(call SAGT,gemischt,netz_bezug_wh und netz_einspeisung_wh sind dort leer)
	$(call SAGT,gemischt,Unvollständig gemessen: In 1 Viertelstunde wurde das Netz weniger als 810 von 900 s gelesen)
	$(call SAGT,gemischt,Unvollständig gemessen: 1 der genäherten Viertelstunden)
	$(call SAGT,gemischt,Hinweis: 2 Viertelstunden sind unvollständig gemessen)
	$(call SAGT,gemischt,Hinweis: Für 4 Viertelstunden ist keine Messzeit aufgezeichnet)
	@echo "alle Faelle bestanden"

clean:
	rm -rf $(B)

.PHONY: all test clean
