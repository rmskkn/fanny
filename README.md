# Fanny — a USB PWM fan controller

![PCB 3D view](hardware/pcb_3d.png)

A USB-controlled fan controller board built around an STM32F103CBT6 MCU.
It drives four 12 V PC fans and reads four analog sensors. The board shows
up on the host as a USB CDC serial port (`/dev/ttyACM*` or `COMx`).

## Key features

- **4 independent fan channels.** Each one switches between `pwm` (4-pin
  signal control) and `dc` (3-pin supply chopping) at runtime. The `dc`
  chop frequency is set per channel, from 5 to 1000 Hz.
- **4 analog inputs** for NTC or voltage sensors plus 12 V rail sensing. All
  share one ADC scan with mV conversion.
- **Tach and stall detection** on all 4 channels. Fans 1-3 are counted by
  hardware timers, fan 4 by a level-checked interrupt.
- **Hardware failsafe by design.** Every control line rests in its "fan on"
  state by default, held there by pull resistors alone. A fan runs at
  100% on power-up, after a crash, or while the MCU sits in reset. No
  firmware or host required.
- **Text protocol over USB CDC.** Comes with a Python CLI (`fanctl`) and
  a daemon (`fancontrold`) for temperature or GPU-temperature curves,
  installable with pip.

## Repository structure

```
.
├── firmware/          MCU firmware
│   ├── Core/          clocks, SysTick, linker script, board pin map
│   ├── Drivers/       libopencm3 submodule
│   ├── USB_DEVICE/    USB CDC-ACM device
│   ├── App/           fan, pwm, tach, protocol, thermal, safety
│   └── tests/         host-side unit tests
├── hardware/
│   ├── kicad/         schematic, symbol lib, board
│   ├── case/          3D-printed tray and cover (FreeCAD script, STEP, STL, renders)
│   ├── bom.csv        bill of materials
│   ├── pcb_3d.png     3D render of the placed board
│   ├── pcb_top.png    placement plot seen from the top
│   └── datasheets/    links to the key datasheets
└── host/              host tools package: fanctl, fancontrold, fwtool (pyserial)
```

## Prerequisites

KiCad 10.0.7, arm-none-eabi-gcc, OpenOCD, and Python 3 with pyserial:

```sh
# Arch
sudo pacman -S kicad arm-none-eabi-gcc arm-none-eabi-newlib openocd python python-pyserial

# Ubuntu 24.04
sudo add-apt-repository ppa:kicad/kicad-10.0-releases
sudo apt update
sudo apt install kicad gcc-arm-none-eabi openocd python3 python3-serial
```

You also need an ST-Link V2 programmer wired to the SWD header J13 to
flash firmware. FreeCAD 1.1 is only needed to change the printed case.

`make analyze` (clang static analyzer over the firmware, see Build below)
needs clang-23 specifically; a different major version can enable a
different default set of checkers, which has produced false positives on
this codebase before.

```sh
# Arch: clang already provides a clang-23 symlink, nothing extra to install
sudo pacman -S clang

# Ubuntu 24.04: its own archives don't carry clang-23, so use the LLVM
# project's own installer instead
wget https://apt.llvm.org/llvm.sh
chmod +x llvm.sh
sudo ./llvm.sh 23
```


## Hardware design

### Block overview

```mermaid
flowchart TB
    classDef power fill:#fde3d8,stroke:#e2572b,color:#111
    classDef usb fill:#dbe7ff,stroke:#2f6fed,color:#111
    classDef mcu fill:#e8d7f5,stroke:#5b4b8a,color:#111
    classDef pwm fill:#d7f5df,stroke:#2f9e44,color:#111
    classDef dcmode fill:#fdecc3,stroke:#c77f00,color:#111
    classDef tach fill:#d7f5df,stroke:#0f9b8e,color:#111
    classDef analog fill:#fbd9e8,stroke:#c2255c,color:#111

    subgraph PWR["Power 12 V"]
        PSU["12 V PSU"] --> J1["J1 Mate-N-Lok"] --> F1["F1 PTC 2.5A"] --> D2["D2 Schottky"] --> V12["+12V"]
        V12 --> FANV["fan +12V x4"]
        V12 --> DIV["10k/3.3k divider"] --> PA4["PA4 ADC"]
        V12 --> D3["D3 1N4148WT"] --> U1["U1 AMS1117-3.3"]
    end

    subgraph USB3V3["USB / 3V3"]
        USB["J12 USB-C"] --> ESD["U3 USBLC6 ESD"]
        USB --> P5V["+5V_USB"] --> D12["D12 B5819W"] --> U1
        U1 --> V33["+3V3"] --> R50["R50 0R"] --> V33A["+3V3A"]
    end

    subgraph MCU["MCU U2 STM32F103CBT6"]
        subgraph PWMSIG["PWM signal on fan pin 4"]
            TIM4["TIM4 PB6..PB9 25kHz"] --> BSS["BSS138 open drain"] --> FPWM["fan PWM pin"]
        end
        subgraph DCMODE["DC-mode motor switch per channel"]
            QINV["Q_inv BSS138"] --> QEN["Q_en gated by FANn_DCEN"] --> QPNP["Q_pnp AO3401A pull-up"] --> QHS["Q_hs AO3401A"] --> FSW["fan +12V motor switch"]
            GPIO["PA6 PA7 PA8 PB1 GPIO chop 5..1000Hz"] --> QEN
        end
        TIM4 -. held high in DC mode .-> QINV
        subgraph TACHLANE["Tach"]
            FT["fan tach"] --> PU["10k pull-up"] --> RC["RC filter"] --> EXTI["TIM1/2/3 counters, EXTI PB15"]
        end
    end

    subgraph ANALOG["Analog inputs"]
        SENS["sensors"] --> RCB["1k + 100n + BAT54S"] --> ADC["PA0..PA3 ADC x4"]
    end

    class PSU,J1,F1,D2,V12,FANV,DIV,D3,U1 power
    class PA4 mcu
    class USB,ESD,P5V,D12,V33,R50,V33A usb
    class TIM4,BSS,FPWM pwm
    class QINV,QEN,QPNP,QHS,FSW,GPIO dcmode
    class FT,PU,RC,EXTI tach
    class SENS,RCB,ADC analog
```

### Pin map

| Function | Pins | Peripheral |
|---|---|---|
| Fan 1–4 PWM signal, held high in DC mode so Q_inv stays on | PB6 PB7 PB8 PB9 | TIM4 CH1–4 at 25 kHz |
| Fan 1–4 DC-mode enable and motor-switch chop | PA6 PA7 PA8 PB1 | plain push-pull GPIO, toggled from the 10 kHz SysTick at the channel's `dcfreq` |
| Fan 1–3 tach | PA9 PA15 PB5 | TIM1 CH2, TIM2 CH1 (partial remap 1), TIM3 CH2 (partial remap), each in external clock mode counting falling edges in hardware |
| Fan 4 tach | PB15 | EXTI15 on both edges, counted only on a real high-to-low level change |
| AIN1–AIN4 | PA0–PA3 | ADC1 IN0–IN3 |
| 12 V sense | PA4 | ADC1 IN4 |
| USB | PA11 (D-) PA12 (D+) | USB FS device |
| SWD | PA13 PA14 | debug and first flash |
| Status LED | PC13 | active low, flashes once per host line |

### Compatibility

Verified against the [Intel 4-wire PWM fan spec rev 1.2](https://www.konilabs.net/docs/standards/fan/intel_4wire_pwm_fans_specs_rev1_2.pdf):

| Spec requirement | Board implementation | Status |
|---|---|---|
| Pinout of GND then +12 V then tach then PWM | `Fan_4pin` header wired in that order | Match |
| PWM must be open-drain or open-collector with the fan pulling up | BSS138 open-drain transistor where the MCU only sinks | Match |
| PWM frequency between 21 kHz and 28 kHz with 25 kHz nominal | TIM4 at 72 MHz / 2880 which is exactly 25.000 kHz | Match |
| A released PWM line must run the fan at full speed | 100 kΩ pull-down holds the transistor off until firmware drives it | Match |
| Tach must be open-collector and pulled up at 2 pulses per rev | 10 kΩ pull-up to 3.3 V with `TACH_PULSES_PER_REV = 2` in firmware | Match |
| Tach pull-up rail of 5 V or less into a tolerant input | Pulled to 3.3 V. PA9, PA15 and PB15 are 5 V tolerant; PB5 is not, so fan 3 needs the 3.3 V pull-up | Match |

### Analog inputs (AIN1–AIN4)

Each input is a 2-pin JST PH connector carrying SIG and GND. The
conditioning chain works like this:

- A 10 kΩ pull-up to 3V3A. Together with a 10 kΩ NTC to GND it forms a
  ratiometric temperature divider. Leave it unfitted for voltage-output
  sensors.
- A 1 kΩ series resistor and 100 nF to GND for anti-aliasing and sample
  charge.
- A BAT54S clamp to GND and 3V3A. PA0–PA3 are **not** 5 V tolerant.

The ADC references VDDA. The firmware measures VREFINT so it can report
millivolts corrected for the actual supply voltage.

#### Choosing an NTC

The on-board pull-up is 10 kΩ, matched to a 10 kΩ NTC with B=3950 (`ntc_r25 =
10000`, `ntc_beta = 3950` in the fan daemon config, both already the
defaults). Any bare 2-wire 10 kΩ/B3950 probe plugs straight in, SIG and GND,
no third wire needed — this is what the probe bundled with the
[Skip0ner 1X4L fan-1248 conf v1](https://skiponer.com/1x4l-pwm-fan-controller-manual/)
module is. Expected mV at a given temperature:
`hardware/datasheets/NTC-10k-B3950 Response Curve.md`, taken from the
10k/3950 column of Focusensing's
[10k thermistor reference chart](https://www.focusensing.com/10k-thermistor-chart-type-2-vs-type-3-vs-3950-tables_n196).
The onboard autocurve mode (`auto on`) uses the same table, baked into
`firmware/App/ntc_calib.h`. The firmware saves `auto on` or `auto off` to
flash with the curves, so a board that reboots without a host comes back in
the same mode.

A different R25 needs a matching pull-up swap, since the pull-up sets both
the divider's output range and the firmware's calibration constant: match
`ntc_r25` (host) and `ntc_calib_ain1..4` (firmware) to the new part's R25 and
B, and re-check `fanctl get`'s `ain N mv` against a known temperature
before trusting the curve.

### MCU

U2 is an STM32F103CBT6 soldered to the board. The firmware uses the
64 KB flash map of the STM32F103C8, which the CBT6 also covers.

- **Clock:** an 8 MHz crystal (Y1) with 27 pF load caps (C16, C17).
- **Boot:** R49 holds BOOT0 low, so the MCU always starts from flash.
- **Decoupling:** 100 nF caps and a 4.7 µF bulk cap on +3V3, plus 10 nF
  and 1 µF on VDDA.
- **SWD:** header J13 carries 3V3, SWDIO, SWCLK, NRST and GND, in that
  order from pin 1. A blank board takes its first flash here.
- **Status LED:** LED2 on PC13, active low. It flashes once per line from
  the host and blinks fast while the failsafe holds.

### Power

- **12 V input:** a Mate-N-Lok connector, a PTC that holds 2.5 A, then an
  SS54 Schottky diode (anode toward the PTC) that blocks a reversed supply
  instead of tripping the PTC. The PTC resets on its own, so a miswire
  leaves nothing to replace.
- **3.3 V supply:** U1 (AMS1117-3.3) makes 3.3 V from either input. 12 V
  reaches the U1 input through D3 and USB 5 V through D12 (B5819W), so the
  board runs from USB alone, from 12 V alone, or from both. The two diodes
  keep USB from back-feeding the 12 V bus and 12 V from back-feeding the USB
  VBUS line. With both present, the 12 V path sits higher and carries the
  load. +3V3A, the analog rail for VDDA and the sensor pull-ups, comes from
  +3V3 through the 0 Ω link R50.
- **12 V monitoring:** a 10 kΩ/3.3 kΩ divider with a 100 nF filter cap into
  PA4. Full scale lands near 13.3 V, so a supply above that reads as 13.3 V.
- **USB:** a USB-C receptacle (J12) on the board edge. R51 and R52 are the
  5.1 kΩ CC pull-downs that make a USB-C host turn on 5 V, U3 (USBLC6-2SC6)
  clamps ESD on D+, D- and VBUS, and R53 is the 1.5 kΩ D+ pull-up. The
  firmware pulls D+ low for 10 ms at boot and before every reset, so the
  host re-enumerates the board.

## BOM list

The full bill of materials is in [`hardware/bom.csv`](hardware/bom.csv).

## Case

![Case with the cover lifted](hardware/case/case_exploded.png)

[`hardware/case/`](hardware/case/) holds a two-part printed case: a low tray
and a cover. Both parts print without supports and weigh about 27 g together
in PLA.

The PCB screws onto four standoffs in the tray with M2x6 self-tapping screws.
The tray wall stands 2 mm above the board, so the tray works on its own
too.

The cover sits on the tray wall, and a lip inside the wall holds it by
friction. Each fan header gets a window wide enough for a finger on the plug
latch. More windows sit over the sensor inputs and the 12 V input, and a
notch in the side leaves room for the USB plug.

All sizes are constants at the top of `fan_controller_case.py`. After you
change one, rebuild the FreeCAD document, the STEP files and the STLs:

```sh
cd hardware/case
freecadcmd fan_controller_case.py
```

Run `freecad fan_controller_case.py` instead to also redraw the two images
above. The FreeCAD window opens for a few seconds and closes on its own.

The cover underside sits 10.4 mm above the PCB top. J1 is the tallest part
and sets that height (`POWER_IN_H`, 12 mm above the PCB underside), so
measure your J1 and raise `POWER_IN_H` if it stands taller.

## Firmware

### Build

```sh
git clone --recurse-submodules git@github.com:rmskkn/fanny.git
cd fanny
make full_fw         # firmware/build/fanny.bin: bootloader + app, boots on its own
make flash_fw        # flash it, OpenOCD + ST-Link over SWD
make test            # firmware and host/ tests
make analyze         # clang static analyzer over the firmware sources
```

The first build also compiles libopencm3 for STM32F1 and runs
`git submodule update --init` if the clone has no submodule checkout yet. The
same targets work from inside `firmware/`.

`make flash_fw` wraps this OpenOCD call, with an ST-Link programmer on the
SWD header J13. `fanny.bin` has no load address of its own, so one is
given on the command line, the start of flash on this MCU:

```sh
openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
    -c "program firmware/build/fanny.bin verify reset exit 0x08000000"
```

`bootloader.elf`/`fanny_app.elf` still build alongside it, kept for
`arm-none-eabi-size` and debugging, but flashing a blank board only ever
needs `fanny.bin`.

### Updating firmware over USB

A blank board's first flash still needs SWD, with `make full_fw` and
`make flash_fw` above. Every update after that goes over the same USB CDC
link the host tools already use, no SWD required.

To flash a published release without building anything locally, grab
`fanny_ota.bin` from the [releases
page](https://github.com/rmskkn/fanny/releases) and send it as is with
`fwtool`, which comes with the [host tools](#host-tool):

```sh
fwtool flash fanny_ota.bin
```

This sends `update` over the running app's own line protocol, which
reboots the board into its bootloader. `fwtool.py` asks the bootloader
for a hash of each 256-byte chunk it holds, then sends only the 1 KB
flash pages that differ. Flashing the same build twice sends almost
nothing. The bootloader checks the whole image's SHA-256 before it
boots it.
To build the app from source and flash it the same way:

```sh
make flash_ota
```

That builds `firmware/build/fanny_app.bin` and runs `fwtool.py flash` on
it. It finds the board by its `/dev/serial/by-id/` name, since the
`ttyACM` number can change after a reset; set `PORT=` to pick another.
To watch the update as it happens:

```sh
make flash_ota VERBOSE=1
```

`VERBOSE=1` prints every frame, the board's chunk hashes and the plan
steps on stdout. `TRACE=/tmp/ota.log` writes the same log to a file. The
direct form of the same call is:

```sh
python3 host/fwtool.py flash firmware/build/fanny_app.bin -v 0 -t /tmp/ota.log
```

`-v` seals a version number into the image; it's needed here only
because `flash` is given a raw, unsealed binary. This bootloader doesn't
check the value, so any one works for a local build. `build` defaults it
to 0 when left out; release builds set it from the tag instead (see the
release workflow). To build that sealed image without flashing it:

```sh
python3 host/fwtool.py build firmware/build/fanny_app.bin -o update.img
```

The image format `fwtool.py` builds, and the bootloader checks, comes from
the `firmware/Bootloader/chunky` submodule
([rmskkn/chunky_mcu_updater](https://github.com/rmskkn/chunky_mcu_updater)).

### Failsafe behaviour

All fans run at 100 % whenever the controller is not in control and that holds
in both `pwm` and `dc` mode. Fan power comes straight from 12 V so this needs
nothing but 12 V present. The PWM signal line and the motor switch and the
DC-mode enable all rest in their "fan on" state. Pin 4 is released and
`R_gpd` holds the motor switch on and `R_dcen` holds the enable off. Either
mode reaches 100 % the same way.

| Case | Result |
|---|---|
| Power-up before the first command from the host, `auto off` saved | 100 % at reset, then the curve fallback below within 1 s |
| Power-up with `auto on` saved | Each fan follows its temperature curve from boot, with or without a host |
| USB unplugged or host powered off, `auto on` | The MCU stays powered from 12 V through U1 and keeps driving each fan from its temperature curve |
| USB unplugged or host powered off, `auto off` | The MCU stays powered from 12 V through U1, gets no commands, and after 20 s falls back to the curves as in the last row |
| Supply sags below the reset threshold of the STM32 near 1.9 V | MCU held in reset and both switches rest on at 100 % |
| Firmware hangs | Watchdog resets the MCU after 1 s and both switches rest on during reset at 100 % |
| No valid command for 20 s while the MCU is still powered and `auto off` | Firmware failsafe sets 100 %, the LED blinks fast and the mode stays unchanged. Within 1 s each fan falls back to its saved curve. A channel with no curve or a bad sensor stays at 100 %, and a corrupted curve on any channel keeps every fan at 100 %. The next valid command hands control back to the host |

Running `fanctl.py watch` or a control daemon keeps the 20 s timer from
expiring. A fan is flagged `stall=1` when its duty sits above 0 but its tach
reads 0 RPM for 3 s. Fans without a tach wire always show this flag.

### Host commands

The protocol is text over USB CDC and the baud rate is ignored. Each command
is one line ending in `\n` and each reply ends with `ok` or `err <reason>`.

```
> set 2 40          duty 0..100 for fan 1..4 or "all"
ok
> mode 3 dc         pwm (4-pin) | dc (3-pin)
ok
> dcfreq 3 25       dc-mode chop 5..1000 Hz for fan 1..4 or "all"
ok
> get
fan 1 mode=pwm duty=100 rpm=1590 stall=0 curve=none dcfreq=25
fan 2 mode=pwm duty=40 rpm=780 stall=0 curve=none dcfreq=25
fan 3 mode=dc duty=100 rpm=1200 stall=0 curve=none dcfreq=25
fan 4 mode=pwm duty=100 rpm=0 stall=1 curve=none dcfreq=25
ain 1 raw=2047 mv=1649
...
v12 mv=12043
vdda mv=3302
mcu temp=31.4
failsafe=0
ok
> ping              keepalive
ok
```

## Host tool

The host tools are one Python package in `host/`. It installs three
commands: `fanctl` (the command-line client), `fancontrold` (the curve
daemon below) and `fwtool` (firmware updates over USB). pipx puts them in
`~/.local/bin`:

```sh
pipx install ./host                 # from a checkout
pipx install "git+https://github.com/rmskkn/fanny.git#subdirectory=host"   # no clone needed
```

Plain `pip install ./host` works too, inside a virtualenv. The scripts
still run from a checkout without installing, after
`pip install -r host/requirements.txt`, as `python3 host/fanctl.py ...`.

```sh
fanctl -p /dev/ttyACM0 get
fanctl set all 50
fanctl mode 3 dc
fanctl dcfreq 3 25
fanctl watch -i 2
```

### Setting one fan

Use the fan number from 1 to 4 in place of `all`. Fan 1 is header J4 and fan
4 is header J7.

```sh
fanctl set 1 50      # fan 1 to 50 %
fanctl set 3 80      # fan 3 to 80 %
fanctl set 4 0       # fan 4 to 0 % (some fans keep turning slowly)
fanctl -p /dev/ttyACM1 set 2 40   # board on another port
```

- Each command sets one fan or all fans. Lists such as `1,2` and ranges such
  as `1-3` are not accepted.
- To check a fan run `fanctl get` and read the
  `fan N mode=... duty=... rpm=...` line.
- With `auto off`, settings hold only while the host keeps talking to the
  board. When no command arrives for 20 s the fans fall back to the saved
  curves, or 100 % without them. Keep `fanctl watch` or a control daemon
  running to hold the values.
- `mode <1-4|all> pwm|dc` picks the speed-control path for a channel: `pwm`
  for a 4-pin fan, `dc` for a 3-pin fan. It falls back to `pwm` at every
  boot and after every reconnect so the channel of a 3-pin fan needs
  `mode N dc` sent again each time.
- `dcfreq <1-4|all> <5-1000>` sets how fast a `dc` channel chops the fan
  supply, in Hz. It starts at 25 Hz and returns there after every reset,
  like `mode`. The right value depends on the fan. Near 25 kHz a fan's
  input capacitor stays charged and the fan runs close to full speed at any
  duty, while a few tens of Hz lets the speed follow the duty. `pwm`
  channels ignore it.

The `FanController` class in `fanctl.py` can be imported to build a control
daemon. One example is a daemon that maps an NTC reading from `ain` onto a fan
duty. For a 10 kΩ NTC sitting on the 10 kΩ bias resistor the resistance is
R<sub>NTC</sub> = 10 kΩ × mV / (VDDA − mV).

### Fan control daemon

`fancontrold` (`host/fancontrold.py`) is exactly that daemon. It reads an
INI config shown in `host/fancontrol.conf.example`. The config can set each
of the four channels to a constant duty or to a temperature curve driven by
one AIN input or to a curve driven by the temperature of an NVIDIA GPU
through `sensor = gpuN` read via `nvidia-smi` using the higher of the core
and memory temperature. A managed channel also takes `type = pwm` for the
4-pin default or `type = dc`
for a 3-pin fan, and `dc_freq = N` to set its chop frequency. The daemon
sends `mode` and `dcfreq` once at startup and again after every reconnect
because a firmware reset returns every channel to `pwm` at 25 Hz. It sends
`auto off` at the same points, because the board ignores `set` while `auto on`
runs. Stopping the daemon leaves the board in `auto off`, so run
`fanctl auto on` to hand control back to the board. Every cycle
it re-sends the duty of each managed channel which doubles as the ping that
holds off the 20 s firmware failsafe. A channel with no `[fanN]` section is
left alone. `nvidia-smi` must be on `PATH` and no extra Python dependency is
needed.

For a `gpuN` sensor install the proprietary NVIDIA driver which provides
`nvidia-smi`:

```sh
# Arch
sudo pacman -S nvidia nvidia-utils

# Ubuntu 24.04
sudo apt install nvidia-driver-550
```

Reboot the machine to load the nvidia modules. Verify with
`nvidia-smi --query-gpu=index,temperature.gpu,temperature.memory --format=csv`.

```sh
cp host/fancontrol.conf.example ~/.config/fancontrol.conf
# edit ~/.config/fancontrol.conf for your sensors and curves
fancontrold                                 # foreground, Ctrl-C to stop
```

To run it as a systemd user service:

```sh
mkdir -p ~/.config/systemd/user
cp host/systemd/fancontrold.service ~/.config/systemd/user/
# ExecStart runs ~/.local/bin/fancontrold (pipx); edit it for a virtualenv install
systemctl --user daemon-reload
systemctl --user enable --now fancontrold.service
loginctl enable-linger "$USER"   # only if the board must run with no user session logged in
```

## Known limits

- **0 % doesn't stop every 4-pin fan in `pwm` mode** (fan-dependent). It does
  stop the fan in `dc` mode.
- **Duty 1-100 % maps to 10-100 % on the PWM line.** A Noctua NF-P12 PWM
  won't start below 10 % and stops below about 6 % even after a spin-up, so
  the firmware never sends less than 10 % unless you set 0 %. At 1 % that fan
  runs at about 200 rpm. Every other setting lands a little above its raw
  value: 50 % sends 55 %.
- **The lowest usable `dc` duty depends on the fan and on `dcfreq`.** A
  3-pin fan tested at 25 Hz kept turning at about 300 rpm down to 10 %. A
  stopped fan set below 30 % first runs at 30 % for 2 s to get started. Set
  a curve minimum above the point where your fan stops.
- **Fan 4 tach uses an interrupt, not a hardware counter.** Each counter
  needs a whole timer, and the STM32F103 has four: TIM1-TIM3 count fans
  1-3 and TIM4 makes the PWM. Fan 4 runs on EXTI15 with a pin-level check
  that ignores spikes shorter than the interrupt entry time (about 0.5 us).
  Longer glitches still count, and edges closer together than the handler
  runtime can merge.
- **JTAG is off** because fan 2 tach uses PA15. SWD on PA13/PA14 still
  flashes and debugs the board.
- **Tach in `dc` mode comes from pulse stretching.** A chopped fan loses
  power on every off-phase, so its tach line carries the chop instead of
  the rotation. Every 2 s the firmware holds the supply on until three tach
  edges arrive (500 ms at most), skips the first 1 ms, and works out rpm from
  the edge spacing. Each stretch briefly speeds the fan up, which may be
  audible at low duty. It also adds some on-time, which keeps a slow fan
  turning a bit below the duty it would stall at otherwise.
- **Low chop frequencies can be audible.** A few tens of Hz can tick and
  1 to 5 kHz can whine. Pick the `dcfreq` that sounds best with your fan.

## Special thanks

These open-source projects helped build the project:

1. [KiCAD-MCP-Server](https://github.com/mixelpixx/KiCAD-MCP-Server) by
   mixelpixx drives KiCad schematic and PCB edits over MCP.
2. [freecad-mcp](https://github.com/neka-nat/freecad-mcp) by neka-nat drives
   FreeCAD over MCP for the printed case.
3. [KiCadRoutingTools](https://github.com/drandyhaas/KiCadRoutingTools) by
   drandyhaas reroutes nets that fail DRC.

## License

Copyright © 2026 Roman Skakun.

The hardware and the code use different licenses.

The hardware design files in `hardware/` (KiCad project, BOM, renders, and
the case model files) are licensed under
[Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International](LICENSE)
(CC BY-NC-SA 4.0). You may build, modify and share the design for personal
and other non-commercial purposes, with attribution and under the same
license. Commercial use needs a separate written license from the copyright
holder. That includes selling assembled boards, bare PCBs or kits.

The 3D models in `hardware/kicad/3dmodels/` are copied from the KiCad
library and keep their own CC-BY-SA 4.0 license with the KiCad libraries
exception. See [`hardware/kicad/3dmodels/README.md`](hardware/kicad/3dmodels/README.md).

The code in `firmware/`, `host/`, `scripts/`, `hardware/scripts/` and the
case generator `hardware/case/fan_controller_case.py` is licensed under the [GNU General Public License v3.0](LICENSE-GPL-3.0). You
may use, change and redistribute it, including commercially, as long as you
release the source of every version you distribute under the same license.

`firmware/Drivers/libopencm3` is a submodule under its own LGPL-3.0 license
and is covered by neither of the above.
