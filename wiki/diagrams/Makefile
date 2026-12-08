# SPDX-License-Identifier: BSD-3-Clause
# Render all Open-IOV PlantUML architecture diagrams to high-DPI PNGs.

PLANTUML ?= plantuml
PUML_SRCS := $(wildcard *.puml)
PNG_OUTS  := $(patsubst %.puml,rendered/%.png,$(PUML_SRCS))

.PHONY: all clean

all: $(PNG_OUTS)

rendered:
	mkdir -p rendered

rendered/%.png: %.puml theme.iuml | rendered
	$(PLANTUML) -tpng -o rendered $<

clean:
	rm -rf rendered/*.png
