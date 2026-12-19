# Forward distance trim

The optional per-device integer setting `fwd_trim` uses parts per thousand
from −20 to +20. Missing settings default to zero. Set zero to revert.
A positive value increases measured left wheel progress and decreases
measured right wheel progress in forward distance control only. At 11 the
factors are 1.011 and 0.989. The raw counters, reverse, turn commands and
direct speed control keep their original units and logic.

Use the existing coefficient command with type int, then verify the saved
value and create a fresh Robot. Retest any reset or docking routines that
invoke forward distance motion. This build installs no site-specific value.
Do not infer a production coefficient from the example. Compare repeated
runs on a clear course using the camera at two speeds and multiple starts.
