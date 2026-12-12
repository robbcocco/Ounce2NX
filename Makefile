SHELL := /bin/bash

DEVKITPRO ?= /opt/devkitpro
DEVKITARM := $(DEVKITPRO)/devkitARM
DEVKITA64 := $(DEVKITPRO)/devkitA64
export DEVKITPRO
export DEVKITARM
export DEVKITA64
export PATH := $(DEVKITPRO)/tools/bin:$(DEVKITPRO)/devkitA64/bin:$(PATH)

.PHONY: all app game gui shader-tools check-cave check-public clean

all: app

# build/o2n-game.nso + .npdm (the runtime every game title runs) and
# build/Ounce2NX.nro (the settings app: src/settings, borealis, CMake).
app:
	$(MAKE) -C app FRONT=game
	./scripts/build-settings.sh switch

# One game's installable title, build/games/<name>.nsp, from a game profile
# (see scripts/pack-game.py).
game: app
	@if [ -z "$(PROFILE)" ]; then echo "game: set PROFILE=games/<folder> (a game profile, docs/profile.md)"; exit 2; fi
	python3 -I scripts/pack-game.py pack "$(PROFILE)"

# The desktop app (src/gui): build/gui/ounce2nx-gui. Needs cmake, ninja and
# SDL2. See docs/building.md.
gui:
	./scripts/build-gui.sh

# The offline shader tools under external/ (uam with Ounce2NX's patch, the
# translator, Python for the extractor): needs meson, ninja, mako and the
# .NET 10 SDK. See docs/building.md.
shader-tools:
	./scripts/build-shader-tools.sh

# The profiles' cave code (games/*/asm) against the .ini files
# scripts/o2n_cave.py made from it. Needs devkitA64.
CAVE_SRC := $(wildcard games/*/asm/*.s games/*/versions/*/asm/*.s games/*/parked/asm/*.s)
check-cave:
	python3 -I scripts/o2n_cave.py --check $(CAVE_SRC) && echo "check-cave: $(words $(CAVE_SRC)) source(s) match"

# No private data, local paths or game files in the tree.
check-public:
	./scripts/check-public-tree.sh

clean:
	$(MAKE) -C app FRONT=game clean
	rm -rf app/build/settings-ui build/settings-desktop
	rm -rf build
