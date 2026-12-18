# Reverse stop bench check

HAMK reported firmware revision 4b98e880b, variant HAMK_OTA. The retained build
dated 2026-10-07 and a fresh compilation of modules/lineRobot.py with the
matching mpy-cross produce the same lineRobot.mpy SHA-256
`510749a6f597549c3ea5ac29c1969c0b4970b17c77840c2f4dbc58cf139cd8c5`.
This compares local build artifacts. It does not read back the running flash
or exclude a filesystem override.

The stock reverse method calls stop in finally. Both motor channels receive
zero duty before the regulator and encoder resets. In the field probe the extra
encoder reads take place in reset_encoders, also called at the start of a move.
The host test compares commanded PWM writes with identical simulated counts
and clock advances. It cannot reproduce interrupt latency or electrical output.

## Attended run only

Use a separate bench isolated from the student queue, reset jobs and scheduled
charging. Secure the chassis with both drive wheels clear, keep hands and wires
clear and have an operator at the motor power disconnect. Do not run through
a course checker that automatically drives to a start position. Do not proceed
if any prerequisite is missing. Disconnect motor power immediately on unexpected
motion. Software cleanup cannot cover a stalled interpreter or driver failure.

Record all four PWM inputs at the driver with an independent logic analyser.
Verify the actual pin configuration and board reference before connecting.
Capture the last reverse command and at least three seconds after it ends.
Compare against encoder counts and video of both wheels.

Load tools/bench_stop.py temporarily on the bench and use a single stock Robot.
Importing the helper alone does not move the robot. One explicit call performs
one 30 cm equivalent reverse move. There is no automatic second move.

```python
from lineRobot import Robot
import bench_stop
robot = Robot()
bench_stop.trial(robot, 40, wheels_lifted=True)
```

Only after reviewing a clean trial, under the same attended conditions, run
one trial with speed 65. Stop on any anomaly. The instrument reports elapsed
milliseconds since method return, four PWM duty register readings, and signed
left/right encoder counts since the stock reset. A nonzero duty or a change
above eight counts between consecutive samples starting with the 200–550 ms
interval aborts observation and reissues zero on all outputs. This is a
conservative bench trigger, not a calibration or grading threshold. The helper
does not measure pin voltage. A zero register with a pulsing pin warrants
checking the peripheral, mapping and wiring. With inactive pins, check the
driver output and passive wheel spin independently. A lifted-wheel test does
not measure slip against the floor.

## Host regression

From the repository root run

```sh
python3 -m unittest discover -s ports/esp32/tests -p 'test_*stop.py'
python3 -m unittest discover -s ports/esp32/tests -p test_robot_encoder_api.py
```

The bench monitor compares each encoder with the reading at 200 ms.
Cumulative drift above eight counts on either side also fails the trial.
This diagnostic runs only on the attended stand. It does not change motor control.

The candidate firmware accepts a memory-status system request. Record heap_free,
heap_min, callback_stack_min and outbox_bytes before and after each trial in
the same boot. Values are bytes. The stack minimum describes the current
callback task. These counters do not measure free MicroPython GC space.
The reply uses a fixed buffer, QoS 0 and no retain flag.
