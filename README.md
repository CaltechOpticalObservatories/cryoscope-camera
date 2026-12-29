Split from CaltechOpticalObservatories/camera-interface-v1, branch cryoscope, at commit 2257f06c7effa8dc895db17825ea595b852f439c.
Permanently diverged; nothing is merged in either direction.

# Camera Interface

Camera Detector Controller Interface Software

## Reporting Issues

If you encounter any problems or have questions about this project, please open an issue on the [GitHub Issues page](https://github.com/CaltechOpticalObservatories/camera-interface/issues). Your feedback helps us improve the project!

## Requirements

- **CMake** 3.12 or higher
- **cfitsio** and **CCFits** libraries (expected in `/usr/local/lib`)
- **gtest** (Google Test) library (needed to run unit tests)
- **libmosquitto** and **nlohmann/json** (Ubuntu: `libmosquitto-dev`, `nlohmann-json3-dev`)

### Controller Compatibility

| Archon Controllers                  | ARC Controllers                              |
|------------------------------------|----------------------------------------------|
| `g++ 8.1` or higher (and C++17)    | `g++ 8.3` (and C++17)                        |
|                                    | ARC API 3.6 and Arc66PCIe driver             |

## Build Instructions

1. **Change to the build directory:**

    ```bash
    $ cd build
    ```

2. **Start with a clean build:** Delete the contents of the build directory, including the `CMakeFiles/` subdirectory, but **not** the `.gitignore` file.

    ```bash
    $ rm -Rf *
    ```

3. **Create the Makefile by running CMake** (from the build directory):

   | Archon                 | ARC                              |
   |------------------------|----------------------------------|
   | `$ cmake ..`           | `$ cmake -DINTERFACE_TYPE=AstroCam ..` |

4. **Compile the sources:**

    ```bash
    $ make
    ```

5. **Run the Camera Server:**

    - **As a foreground process:**

        ```bash
        $ ../bin/camerad <file.cfg> --foreground
        ```

    - **As a daemon:**

        ```bash
        $ ../bin/camerad -d <file.cfg>
        ```

   *Replace `<file.cfg>` with an appropriate configuration file. See the example `.cfg` files in the `Config` and `Config/demo` directories.*

6. **(Optional) Run the Archon Emulator:**

    ```bash
    $ ../bin/emulator <file.cfg>
    ```

   *Note: The emulator software will only be compiled when `INTERFACE_TYPE` is set to Archon (default).*

7. **(Optional) Run Unit Tests:**

    ```bash
    $ ../bin/run_unit_tests
    ```

## Status over MQTT

camerad publishes its status to an MQTT broker when `MQTT_HOST` is set in its
configuration file, along with `MQTT_PORT` (default 1883) and `MQTT_TOPIC`
(default `Cryoscope/camerad`). Each item is a retained message on
`MQTT_TOPIC/<item>`, a JSON object of its value(s) plus `Timestamp`, the unix
time in msec when the value last changed. An item is published only when it
changes, and a new subscriber receives the current value of every item from
the broker.

| item          | keys                                                 |
|---------------|------------------------------------------------------|
| `online`      | `online`, false when camerad stops or is lost        |
| `power`       | `power`                                              |
| `open`        | `open`, the connection to the Archon                 |
| `mode`        | `mode`                                               |
| `state`       | `state`: `idle`, `exposing`, `readout`               |
| `frame`       | `frame`, `nframes`: frames read of those requested   |
| `exptime`     | `exptime`, `unit`                                    |
| `imnum`       | `imnum`                                              |
| `lastfile`    | `file`, `status`: how the sequence ended, see below  |
| `compression` | `compression`                                        |

Example payloads, as published:

| item          | payload                                                                 |
|---------------|-------------------------------------------------------------------------|
| `online`      | `{"Timestamp":1766451977543,"online":true}`                             |
| `power`       | `{"Timestamp":1766451977543,"power":"ON"}`                              |
| `open`        | `{"Timestamp":1766451977543,"open":true}`                               |
| `mode`        | `{"Timestamp":1766451977543,"mode":"VIDEORX"}`                          |
| `state`       | `{"Timestamp":1766451977543,"state":"exposing"}`                        |
| `frame`       | `{"Timestamp":1766451977543,"frame":2,"nframes":3}`                     |
| `exptime`     | `{"Timestamp":1766451977543,"exptime":100,"unit":"ms"}`                 |
| `imnum`       | `{"Timestamp":1766451977543,"imnum":6}`                                 |
| `lastfile`    | `{"Timestamp":1766451977543,"file":"/data/cryoscope_0005.fits","status":"COMPLETE"}` |
| `compression` | `{"Timestamp":1766451977543,"compression":"rice"}`                      |

- `power` is one of `UNKNOWN`, `NOCONFIG`, `OFF`, `INTERMEDIATE`, `ON`,
  `STANDBY`, `MISSING` or `ERROR`.
- `mode` is `""` until a mode is selected, and again after an ACF is loaded.
- `unit` is `ms`, or `s` when `longexposure` is on.
- In modes whose exposure is a number of rows (enhancedrx), `exptime` is the
  effective exposure time, computed from the row delta, to 1 usec, e.g.
  `{"exptime":12.346,"unit":"ms"}`, or `null` if it cannot be computed.
- `compression` is one of `none`, `rice`, `gzip` or `plio`.
- `file` is the full path, with the extension for the compression in use.
- `status` is the same as the file's `SEQSTAT` header keyword: `COMPLETE`
  (all frames read), `STOPPED` (a videorx or videorxr sequence stopped after
  frames were lost), `SHORT` (an enhancedrx sequence that lost frames but
  ran to its end), `TIMEOUT` (a frame never arrived) or `ERROR` (any other
  failure). `lastfile` is published whenever `expose` ends once its file is
  named, after the file is closed and before `state` becomes `idle`. Only
  `COMPLETE` means `frame` reached `nframes`.
- The Last Will, published by the broker when camerad is lost, is
  `{"online":false}` with no `Timestamp`.
- Keys are in alphabetical order; don't rely on their order.

`expose 3` publishes, in order:

    state     {"state":"exposing"}
    frame     {"frame":0,"nframes":3}
    frame     {"frame":1,"nframes":3}
    frame     {"frame":2,"nframes":3}
    state     {"state":"readout"}
    frame     {"frame":3,"nframes":3}
    imnum     {"imnum":...}
    lastfile  {"file":"...","status":"COMPLETE"}
    state     {"state":"idle"}

(`Timestamp` omitted.) `state` stays `exposing` between frames and becomes
`readout` when the last frame's readout begins. `idle` is published however
`expose` ends, including on error. `nframes` is the N in `expose N`.

To watch:

    mosquitto_sub -h <broker> -u "$CAMERAD_MQTT_USER" -P "$CAMERAD_MQTT_PASS" -v -t 'Cryoscope/camerad/#'

or put `-u <user>` and `-P <pass>` on separate lines in `~/.config/mosquitto_sub`
(mode 600), which `mosquitto_sub` reads for default options.

Credentials, if the broker needs them, come from `CAMERAD_MQTT_USER` and
`CAMERAD_MQTT_PASS` in camerad's environment, read once at startup. Put them
in `~/.config/cryoscope/camerad.env`, mode 600, never in git:

    CAMERAD_MQTT_USER=<user>
    CAMERAD_MQTT_PASS=<pass>

`camerad.service` reads that file, but systemd runs the installed copy in
`/etc/systemd/system`, not the one in the repo. After pulling a change to
`watchdog_system/systemd/camerad.service`, from the deploy tree:

    sudo install -m 0644 watchdog_system/systemd/camerad.service /etc/systemd/system/camerad.service
    sudo systemctl daemon-reload
    camera restart

`systemctl cat camerad` shows the unit systemd is running. A camerad started
from a shell instead needs the variables exported there first:

    set -a; . ~/.config/cryoscope/camerad.env; set +a

---

David Hale  
<dhale@astro.caltech.edu>