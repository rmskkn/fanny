# AGENTS.md

Fanny is a USB fan controller: an STM32F103 board that drives four 12 V
fans (`pwm` or `dc` mode per channel) and reads four NTC sensors, with
host tools talking to it over USB CDC. `CLAUDE.md` is a link to this file.

## Project map

- `firmware/`: app, bootloader and USB stack (libopencm3 in
  `firmware/Drivers`). `firmware/Core/board.h` holds the pin map; each
  block lives in a `firmware/App/` module (`pwm.c`, `tach.c`,
  `thermal.c`, `autocurve.c`, `ntc_calib.h`, `protocol.c`). Native unit
  tests are in `firmware/tests/`.
- `host/`: `fanctl.py` (CLI), `fancontrold.py` (curve daemon),
  `fwtool.py` (OTA updates), with tests in `host/tests/`.
- `hardware/kicad/`: root sheet `fan_controller.kicad_sch` with the
  `Analog`, `Fan` (one sheet shared by all four channels), `MCU` and
  `Power` sub-sheets, plus `fan_controller.kicad_pcb`.
- `hardware/case/`: printed case, built by `fan_controller_case.py`.
- `hardware/bom.csv`, `hardware/pcb_3d.png`, `hardware/scripts/`
  (`dk_search.py`), `hardware/scratchpad/ltspice/` (SPICE netlists).
- `.agents/skills` links to `.claude/skills` (project skills).

## Main instructions

- Scan available skills first, every task, before reading code, running
  tools, or forming a plan (user, 2026-11-15).

- When a task touches what a circuit does, read the firmware
  (`firmware/Core/board.h`, then the `firmware/App/` module for that
  block) as the functional reference before any KiCad review (user,
  2026-12-23).

- When creating or editing any skill, follow Anthropic's skill-creator
  skill (`~/.agents/skills/skill-creator`, from `anthropics/skills`), run
  its `scripts/quick_validate.py`, and write each rule short, as "When X,
  do Y" (user, 2026-12-17).

- For any change to the printed case in `hardware/case/`, and for any use
  of FreeCAD or the `freecad` MCP server, read and follow the `freecad`
  skill (`.agents/skills/freecad/SKILL.md`). It reads connector positions
  from the PCB, rebuilds the case headless, and reloads the one FreeCAD
  window kept open for the session (user, 2026-11-22). It also covers the
  server/addon version match and how to restart FreeCAD.
  When launching the FreeCAD GUI, always set `DISPLAY=:0` (user,
  2026-12-17).
  When about to use the `freecad` MCP server, first check for an active
  seat0 session, a live `:0` display and a running FreeCAD on port 9875
  (commands in the skill) (user, 2026-12-17).
  Hermes does not index `.claude/skills`, so open the file with `read_file`
  instead of `skill_view` unless this repo is trusted
  (`hermes skills trust`); then Hermes indexes `.agents/skills` at
  session start.

- Before every commit, run `make` and `make test` from the repo root, even
  when the commit touches only hardware or docs (user, 2026-11-14). Both
  must pass on the exact tree you are committing. If you leave uncommitted
  changes out of the commit, stash them first with
  `git stash push --keep-index`, run both, then `git stash pop`. If either
  fails, stop and report the failure. Don't commit around it.

- Run every project Python command with the repo-local venv `.venv/`
  (user, 2026-12-17). The agent's own `python3`, first on PATH, has no
  pyserial, so `make test` fails with `No module named 'serial'` under it.
  Run every command below from the repo root.
  Create the venv if it is missing:
  ```sh
  uv venv .venv && uv pip install --python .venv/bin/python -r host/requirements.txt
  ```
  Build and test (`host/Makefile` calls `python3` from PATH):
  ```sh
  . .venv/bin/activate && make && make test
  ```
  Host tools and repo scripts:
  ```sh
  .venv/bin/python3 host/fanctl.py -p /dev/ttyACM<N> get
  .venv/bin/python3 host/fancontrold.py ...
  .venv/bin/python3 host/fwtool.py ...
  .venv/bin/python3 hardware/scripts/dk_search.py specs.json [--qty N] [--limit N]
  .venv/bin/python3 .agents/skills/kicad-strip-zone/scripts/strip_kicad_zone.py <board>.kicad_pcb --net GND
  .venv/bin/python3 - <<'EOF'   # inline snippets
  ```
  Three exceptions use other interpreters. Scripts that `import pcbnew`
  (`.agents/skills/freecad/scripts/pcb_boxes.py`) run with
  `/usr/bin/python3`, because only the system Python has KiCad's module.
  The case build runs with `freecadcmd`, which has its own interpreter.
  The `pcb_route` skill's KiCadRoutingTools keeps its `PYTHONPATH` setup.

- Don't commit `.md` files (summaries, notes, plans, design docs) unless the
  user asks to commit that file. `README.md` is the one exception and goes in
  with the change it documents. "Commit all" covers code, hardware and
  `README.md`, not other Markdown.
  `AGENTS.md`, `.claude/skills/` and the `CLAUDE.md` symlink to
  `AGENTS.md` are tracked (user, 2026-12-23).
  `.claude/settings.local.json` stays local and untracked (it holds
  permission config). Don't add it to `.gitignore` (user, 2026-11-12).

- Connect schematic nets with global labels, not wires (user, 2026-10-24).
- For any hard or ambiguous call (placement, part substitution, routing
  conflict, DRC that will not clear), stop and ask rather than guess.
- During verification work (hardware checks, firmware reflash, protocol
  probes), stop at the first issue found: a bug, an unexpected reading, a
  failing check. Don't run further checks past it. Ask the user what to do
  next, naming the exact issue: what was checked, what was observed, what
  was expected (user, 2026-11-16).
- Work one channel at a time and verify before replicating.
- Track width policy (user, 2026-12-23): route signals at 0.3mm by
  default. Signals may drop to 0.127mm only where 0.3mm cannot clear a
  neighboring pad, via, or track (fine-pitch MCU pins, tight corridors).
  Power lines never go below 0.25mm: `GND` is 0.3mm and never wider,
  `+3V3` and `+3V3A` are 0.3mm, and `+12V`, `VIN_12V`, `FANn_12V`,
  `+5V_USB`, `Net-(D12-K)` and `Net-(D2-A)` use 0.6mm where the layout
  allows it and fall back to 0.3mm where it does not.
- When auto-routing a PCB, group the parts by their schematic sheet and
  function block, and move them to free routing room. Keep each part as
  close as possible to the parts it connects to in the schematic: a
  channel's parts stay in one block next to its connector, and an IC's
  decoupling caps stay beside its supply pins (user, 2026-12-23).

- For sourcing BOM parts (new or changed lines), use
  `hardware/scripts/dk_search.py` rather than one-off DigiKey lookups. Feed
  it a JSON list of line items, one entry per nominal/footprint needing a
  part: `[{"ref": "D1", "keywords": "SS54 schottky SMB", "package": "SMB",
  "qty": 1}, ...]`. It queries DigiKey, ranks candidates by price and flags
  package-text mismatches. It only prints a table and never writes
  `bom.csv`; apply the chosen MPN/DigiKey PN by hand after review (user,
  2026-11-15).

- SPICE/LTspice models go in `hardware/scratchpad/ltspice/`. Commit the
  `.cir` netlist only; `.log`, `.raw`, `.db`, `.op.raw` are generated,
  gitignored output (user, 2026-11-26). Run a netlist with a Windows path,
  since a plain Unix path fails silently ("No schematic nor netlist
  specified"):
  ```sh
  wine /usr/share/ltspice/LTspice.exe -b "$(winepath -w <file>.cir)"
  ```

### After a schematic or PCB edit

1. Verify first: ERC and DRC must both come back clean (0 errors) before
   anything downstream is regenerated.
2. Regenerate `hardware/pcb_3d.png`:
   ```sh
   kicad-cli pcb render --output hardware/pcb_3d.png --width 1600 --height 900 \
       --quality high --floor --rotate "-45,0,45" --background opaque \
       hardware/kicad/fan_controller.kicad_pcb
   ```
3. Regenerate `hardware/bom.csv`: diff its `References` column against the
   schematic's reference list and fix any part that was added, removed, or
   swapped.
4. Update `README.md` only where the edit changed what it describes: the
   block diagram, pin map, feature list, or a value/part named in prose
   (e.g. a component swap or removal). Don't touch unaffected sections.

Keep this order. A render taken before DRC passes needs retaking, and a BOM
diffed against an unverified schematic can miss a part that still needs
fixing.

## Tooling gotchas

- A schematic wire connects to any pin whose exact coordinate its path
  crosses, vertex or not, so a long run that passes over a pin shorts to
  it. It does not connect to a wire it crosses without a shared endpoint.
  Route every long run in its own lane and check the net after each add.
- ERC passes legal but wrong nets (duplicate label names merging
  channels, a pin on the wrong row). Verify per net with
  `get_net_connections`, not by ERC count.
- `batch_connect` exceeds the 30 s client timeout on payloads of about 13
  references. The write lands but silently drops the tail entries, and
  there is no timeout parameter. Never treat a timed-out `batch_connect`
  as complete; re-verify each net.
- Never run two schematic or PCB mutating MCP calls in parallel against
  the same file. This once truncated `fan_controller.kicad_sch` to 0 bytes.
- `list_schematic_nets` has omitted the GND net while
  `get_net_connections GND` returned it. Prefer per-net queries when it
  matters.
- For a SOT-23 PNP use `Transistor_BJT:MMBT3906` (pins 1=B, 2=E, 3=C), not
  `Device:Q_PNP`: the generic symbol's pin numbers are letters and do not
  match the numeric pads.
- On the PCB side, `delete_trace`/`query_traces` filtered by net name are
  unreliable; use bounding-box queries and UUID-targeted deletes.
  `delete_component`/`move_component` take only a reference, so they cannot
  tell duplicate-reference footprints apart; ask the user to resolve those
  in the GUI.
- On the `kicad` MCP server (KiCAD-MCP-Server), `autoroute` can write
  tracks and vias to the `.kicad_pcb` on disk through the file backend
  while an open PCB editor keeps the old board. `reload_board` and
  `open_board` report success but do not make the GUI re-read the file, so
  `get_board_info` keeps reporting 0 tracks until the user restarts KiCad
  or runs File > Revert. Check the file directly
  (`grep -c "(segment"` and `grep -c "(via$"`, since the via token ends
  its line) before concluding routing
  failed, and never let the GUI save in that stale state: it would
  overwrite the routed file.
