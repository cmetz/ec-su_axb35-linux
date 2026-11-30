# ec-su_axb35-linux
Linux driver for the embedded controller on the Sixunited AXB35-02 board.

Vendors using that board:
  - GMKtec EVO-X2
  - Bosgame M5
  - FEVM FA-EX9
  - Peladn YO1
  - NIMO AI MiniPC
  - Corsair AI Workstation 300

An update to date list can be found [here](https://strixhalo-homelab.d7.wtf/Hardware/Boards/Sixunited-AXB35)

For more details, please have a look at the desevens wiki: https://strixhalo-homelab.d7.wtf/Guides/Power-Mode-and-Fan-Control

# Build instructions
```
$ make
$ sudo make install
$ sudo insmod ec_su_axb35
```

# Devices
```
# Fan devices
/sys/class/ec_su_axb35/fan1/                    - CPU fan 1
/sys/class/ec_su_axb35/fan2/                    - CPU fan 2
/sys/class/ec_su_axb35/fan3/                    - System fan
/sys/class/ec_su_axb35/fanX/rpm            (RO) - current speed in rpm
/sys/class/ec_su_axb35/fanX/mode           (RW) - [auto, fixed, curve]
/sys/class/ec_su_axb35/fanX/level          (RW) - [0-5] (0=0%, 1=20%, ..., 5=100%)
/sys/class/ec_su_axb35/fanX/rampup_curve   (RW) - 5 values (°C thresholds for level 1-5)
/sys/class/ec_su_axb35/fanX/rampdown_curve (RW) - 5 values (°C thresholds for level 1-5)
/sys/class/ec_su_axb35/fanX/duty           (RW) - fan1 and fan2 only: [auto, 1-100] duty override in % (see below)

# Temperature device
/sys/class/ec_su_axb35/temp1/                   - CPU temperature in °C
/sys/class/ec_su_axb35/temp1/temp          (RO) - current
/sys/class/ec_su_axb35/temp1/min           (RO) - min temp measured since dirver load
/sys/class/ec_su_axb35/temp1/max           (RO) - amx temp measured since driver load

# APU device
/sys/class/ec_su_axb35/apu/power_mode      (RW) - [quiet, balanced, performance]
```

# Duty override (fan1, fan2)
On some EC firmware the `mode` and `level` writes no longer move the fans (seen on AXB35-02 boards with BIOS 3.11:
the files take the values, the fans stay on the firmware's curve). The EC's duty override still works. Writing a
percentage sets that fan's duty directly; `auto` hands it back to the firmware's control. The driver also hands both
fans back when it unloads.

```
$ echo 80 | sudo tee /sys/class/ec_su_axb35/fan1/duty
$ echo auto | sudo tee /sys/class/ec_su_axb35/fan1/duty
```

The firmware takes a held fan back after a while without changing the register, so the driver writes the held duty
again every second. `0` isn't accepted: a held 0 % would keep the fan stopped. The override was found in the board's
DSDT by [nathanmarlor/strix-halo-fan-control](https://github.com/nathanmarlor/strix-halo-fan-control).

# hwmon interface (fan curve)
The driver also registers a standard hwmon device named `ec_su_axb35`, so `sensors`, fancontrol, CoolerControl and
node_exporter see it. Find it by name, since the `hwmonN` number can change between boots:

```
$ grep -l ec_su_axb35 /sys/class/hwmon/hwmon*/name
```

| File | |
|---|---|
| `temp1_input`, `temp1_label` | EC CPU temperature (m°C), label `EC` |
| `fan1_input` .. `fan3_input`, `fanN_label` | rpm; `CPU fan 1`, `CPU fan 2`, `System fan` |
| `pwm1`, `pwm2` | duty 0-255; written: the duty for manual mode (0 is rejected) |
| `pwm1_enable`, `pwm2_enable` | `0` full (`max_duty`), `1` manual (`pwmX`), `2` firmware (default at load), `3` curve |
| `pwmX_auto_point1..5_temp`, `_pwm` | the curve: 5 points on the EC temperature (m°C, 0-255), linear in between |
| `pwmX_auto_point1_temp_hyst` | m°C below point 1 at which the fan goes back to the firmware (default 5000) |

In curve mode the fan stays with the firmware (which may stop it) below point 1. The driver takes it over at point 1
and hands it back `temp_hyst` below it. Rising duty applies at once, falling duty drops at most 1 % per second. A
stopped fan may not start at a low duty (on a Bosgame M5 one of two fans stayed at 0 rpm at 30 %), so the driver
starts at 50 % or more when it takes a fan over. If the point temperatures don't rise from point to point, curve
mode holds the full duty until they do. Set the points first, then `pwmX_enable`:

```
$ h=$(dirname $(grep -l ec_su_axb35 /sys/class/hwmon/hwmon*/name))
$ echo 50000 | sudo tee $h/pwm1_auto_point1_temp; echo 77 | sudo tee $h/pwm1_auto_point1_pwm   # 50 °C: 30 %
$ echo 3 | sudo tee $h/pwm1_enable
```

The default curve is 50 °C 30 %, 60 °C 45 %, 70 °C 65 %, 75 °C 80 %, 85 °C 100 %. `pwmX` reads 0 while the firmware
has the fan (its duty isn't readable then). Module parameter `max_duty` (1-100, default 100) caps every duty the driver
sets. On a Bosgame M5 with BIOS 3.11, one of the two CPU fans can't hold 100 % at 97-98 °C (it drops to 1,400-2,000
rpm) while 80 % holds about 3,900 rpm on both, so there `options ec_su_axb35 max_duty=80` is a good choice.

# Python GUI app (needs root to write to /sys/class/ec_su_axb35/*)
to test:
python ./ec-su_axb35-linux-gui.py

to install:
sudo install -m 755 ec-su_axb35-linux-gui.py /usr/local/bin/ec-su_axb35-linux-gui
cp ec-fan-control.desktop ~/.local/share/applications/
