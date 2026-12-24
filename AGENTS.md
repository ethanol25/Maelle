# Working on Maelle

Maelle is a Wii U DS/DSi emulator, forked from NooDS. These are the maintainer's working rules.

## Git and commits

- Never run `git push` unless the user asks for a push in that same message. "Commit" means commit only, and an
  earlier approval doesn't carry over. After a build, a bare "push" usually means uploading it to the Wii U; if it's
  unclear, ask in one line.
- Commit directly on `master`: no branches, no merge commits.
- Commit only finished, verified work, and only when asked. While a console or DSi run is still due, passing Mac checks
  aren't enough: leave the change uncommitted and say what's pending.
- Before offering a commit, measure what the change costs (instruction profile on the Mac, console timing, or both) and
  state it. A change whose cost wasn't measured isn't ready to commit.
- Commit messages claim only what was measured or seen, and state known gaps and untested parts. Don't write "matches",
  "fixed" or "exact" unless it's true, and mark guesses as guesses.
- New files carry only `Copyright 2026 michyprima` in the license header. Keep Hydr8gon's line on files that came from
  NooDS or adapt its code.
- Don't break save states: released users have them. Avoid changing the layout. If it's really needed, ask first, then
  bump `stateVersion` and read new fields only when `version >= N`, so states back to `oldestVersion` still load.

## Testing

- Test on the Mac (`tests/jit/game.sh`) before giving the user anything to run on hardware. Also check statically what
  the emulator doesn't model (MPU regions, caches, SCFG bits, NWRAM overlaps, ELF layout), and say what couldn't be
  checked.
- When a console or DS test is the fastest decisive step, ask for it right away instead of running long, inconclusive
  Mac simulations. GPU renderer glitches usually need this.
- Test JIT changes on both the Mac and the console. Ask for the console self-test (`./build-wiiu-debug.sh jittest`)
  only when it reaches the change; otherwise ask for the real scenario.
- The console self-tests take the user a long time: run them once after a batch of JIT changes, not after each one.
- Before offering to commit a feature, exercise everything it does, not just that it boots: saves with a power cycle,
  clock, rumble, states and menus, in both DS and DSi modes. Show what was tested and what wasn't.
- Before a release, run `tests/jit/bench.sh <last tag>` on Mario Kart DS and Pokémon Black, and `tests/jit/selftest.sh`
  over all ROMs. Report the instruction change.
- When a build warns that a function's control flow or counter count doesn't match its profile, regenerate without
  asking: `tests/pgo/generate.sh`, then `tests/pgo/check.sh`, then commit `pgo/` once the check passes. Warnings that
  only say source locations changed don't count.
- Run sweeps over many ROMs with 12 workers on a shared queue, each with its own `JIT_TEST_GAME_BUILD`.
- Never poll the Wii U over FTP: frequent requests can hang the console. Don't check files repeatedly, list folders to
  monitor a run or retry automatically. Wait until the user says the run is done, then fetch the expected file once.
- For ordinary console tests use the normal `maelle.wuhb`. Make a separately named build only when it has something
  special, such as debug flags or a profiler.
- Give those variants their own `APP_NAME` and `APP_SHORTNAME`, not just another file name, so the Wii U home screen
  tells them apart.

## Priorities and design

- Smoothness first, speed (60 fps) second, input lag third. Don't propose anything that risks uneven frame pacing.
- Prefer low-risk work: speedups that leave the output identical come first, changes to timing or threading last.
- Partial ARM9 speed-ups for single games (`arm9Cost`) are a last resort because they have side effects. Do real speed
  work first.
- Behaviour changes should move closer to real hardware (GBATEK, hardware tests). Other emulators are only hints.
- When restructuring working code, keep its exact behaviour, including exit codes and edge cases. If something must
  change, say so and why.
- When an idea is cheap to try and can be checked on the Mac, build and measure it instead of estimating.
- Implement every DS 3D feature. Usage counts only decide the order.

## Reporting

- After finishing a DS/DSi feature, show the updated table of what's still missing.
- Look at close-ups of UI, layout and frame renders yourself before showing them. Numeric checks alone aren't enough.
