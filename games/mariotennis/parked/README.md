# Parked: frame steps

`asm/80-frame-steps.s` and the `patches/80-frame-steps.ini` made from it run
the game's update several times in one frame of a match, so 30 fps keeps
full game speed without a hidden frame (docs/profile.md, Frame steps). The
profile does not load this folder: the profile's code changes the order of
the game's logic, and a tower stage's next opponent never came in with it.
The present gate (`patches/70-present-gate.ini`) paces 30 fps instead.

`make check` still assembles and tests the code (`check-cave`, `check-a64`).
To use it again, move both files back to `asm/` and `patches/`.
