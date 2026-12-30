// A ramp that a step stops is in the replay log up to its last whole step, with the values reached there as its
// target, so that a replay takes the elements where the run left them and not to the end of the ramp. It has no tag:
// the ramp was not completed, and what waits for its tag did not start.
at [2 seconds, 6 seconds] with law linear, set load "02_1" input "P" from 200 to 240 tagged "ramped";

at [2 seconds, 6 seconds] with law linear, increase load "04_1" input "P" by 20%;

// Without a 'from', each load starts from its own value, so that each has reached another one: one line for each
at [2 seconds, 6 seconds] with law linear, set load ["11_1", "12_1"] input "P" to 300;
