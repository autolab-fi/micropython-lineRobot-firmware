"""Fake clock and PWM for the manual bench tool. No board required."""
import importlib.util
from pathlib import Path
import types
import unittest

spec = importlib.util.spec_from_file_location('bench_stop', Path(__file__).parents[1] / 'tools/bench_stop.py')
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


class Output:
    def __init__(self):
        self.value = 0

    def duty(self, value=None):
        if value is not None:
            self.value = value
        return self.value


class BenchTest(unittest.TestCase):
    def setUp(self):
        self.now = 0
        self.moves = []
        self.outputs = [Output() for i in range(4)]
        self.robot = types.SimpleNamespace(
            in1=self.outputs[0], in2=self.outputs[1], in3=self.outputs[2], in4=self.outputs[3],
            block=False, encoder_position_left=0, encoder_position_right=0,
            move_backward_speed_distance=lambda *args: self.moves.append(args))
        bench.time = types.SimpleNamespace(ticks_ms=lambda: self.now, ticks_diff=lambda a,b: a-b,
                                          sleep_ms=self.sleep)

    def sleep(self, ms):
        self.now += ms

    def test_disarmed(self):
        with self.assertRaises(ValueError):
            bench.trial(self.robot, 65)
        with self.assertRaises(ValueError):
            bench.trial(self.robot, 100, wheels_lifted=True)
        self.robot.in2.value = 150
        with self.assertRaises(RuntimeError):
            bench.trial(self.robot, 40, wheels_lifted=True)
        self.assertFalse(self.moves)
        self.assertEqual(self.robot.in2.value, 0)

    def test_one_move_only(self):
        data = bench.trial(self.robot, 40, wheels_lifted=True)
        self.assertEqual(self.moves, [(40,30)])
        self.assertEqual([x[0] for x in data], [0,20,200,550,1550,2250,3000])

    def test_replay_degrees_as_ticks(self):
        def replay(ms):
            self.sleep(ms)
            self.robot.encoder_position_left = {450:-96, 800:-268}.get(self.now, 0)
        bench.time.sleep_ms = replay
        with self.assertRaisesRegex(RuntimeError, 'Encoder activity'):
            bench.trial(self.robot, 65, wheels_lifted=True)
        self.assertEqual(self.now, 800)
        self.assertEqual(len(self.moves), 1)

    def test_residual_pwm(self):
        self.robot.move_backward_speed_distance = lambda *args: self.robot.in2.duty(72)
        with self.assertRaisesRegex(RuntimeError, 'Nonzero PWM'):
            bench.trial(self.robot, 65, wheels_lifted=True)
        self.assertEqual(self.robot.in2.value, 0)
        self.assertEqual(self.now, 250)

    def test_interrupt_and_channel_failure(self):
        def interrupt(*args):
            self.robot.in2.duty(500)
            raise KeyboardInterrupt
        self.robot.move_backward_speed_distance = interrupt
        with self.assertRaises(KeyboardInterrupt):
            bench.trial(self.robot, 40, wheels_lifted=True)
        self.assertEqual(self.robot.in2.value, 0)
        self.robot.in1.duty = lambda value: 1/0
        self.robot.in4.duty(42)
        with self.assertRaisesRegex(RuntimeError, 'shutdown failed'):
            bench.silence(self.outputs)
        self.assertEqual(self.robot.in4.value, 0)

    def test_slow_drift_accumulates(self):
        def creep(ms):
            self.now += ms
            if self.now > 450:
                self.robot.encoder_position_left += 5
        bench.time.sleep_ms = creep
        with self.assertRaisesRegex(RuntimeError, 'Encoder activity'):
            bench.trial(self.robot, 40, wheels_lifted=True)
        self.assertEqual(self.now, 1800)
