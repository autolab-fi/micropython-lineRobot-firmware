"""Attended bench diagnostic. Import does not initialise or move the robot."""
import time


def duties(outputs):
    return tuple(pin.duty() for pin in outputs)


def silence(outputs):
    # Try all four outputs even if a single channel fails.
    failed = False
    for pin in outputs:
        try:
            pin.duty(0)
        except Exception:
            failed = True
    if failed:
        raise RuntimeError("PWM shutdown failed, disconnect motor power")


def trial(robot, speed, *, wheels_lifted=False):
    """Run one reverse move on a secured stand, never a sequence or a reset."""
    if wheels_lifted is not True or speed not in (40, 65):
        raise ValueError("Supervised lifted wheels and speed 40 or 65 required")
    outputs = (robot.in1, robot.in2, robot.in3, robot.in4)
    samples = []
    fault = None
    try:
        if any(duties(outputs)) or robot.block:
            raise RuntimeError("Expected idle unblocked robot")
        before = (robot.encoder_position_left, robot.encoder_position_right)
        time.sleep_ms(250)
        if before != (robot.encoder_position_left, robot.encoder_position_right):
            raise RuntimeError("Wheels are not stationary")
        robot.move_backward_speed_distance(speed, 30)
        t0 = time.ticks_ms()
        settled = None
        for deadline in (0, 20, 200, 550, 1550, 2250, 3000):
            remaining = deadline - time.ticks_diff(time.ticks_ms(), t0)
            if remaining > 0:
                time.sleep_ms(remaining)
            pwm = duties(outputs)
            counts = (robot.encoder_position_left, robot.encoder_position_right)
            samples.append((time.ticks_diff(time.ticks_ms(), t0), pwm, counts))
            if any(pwm):
                fault = "Nonzero PWM readback after return"
                break
            if deadline >= 550 and max(abs(counts[i]-settled[i]) for i in (0, 1)) > 8:
                fault = "Encoder activity after settling interval"
                break
            if deadline == 200:
                settled = counts
    finally:
        silence(outputs)
    for row in samples:
        print("STOP_SAMPLE", row)
    if fault:
        raise RuntimeError(fault)
    return samples
