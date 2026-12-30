// The second load gives its starting value at 4.5 seconds, and its first step, at 5 seconds, is refused: the ramp has
// applied nothing to it, so that the replay log holds the first load only.
at [2 seconds, 6 seconds] with law linear, set load ["11_1", "12_1"] input "P" to 300;

// A cluster that matches no load gives a ramp without an element, still under way when the run ends.
def load cluster "none" regex "^no_such_load" on load;
at [3 seconds, 20 seconds] with law linear, set load cluster "none" input "P" from 200 to 240;
