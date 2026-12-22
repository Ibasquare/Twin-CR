// What the simulator refuses when an action comes due could not be told when the script was loaded. The action is
// not applied, the event says why, what waits for its tag does not start, and the run goes on.
after 2 seconds, open switch "01_1_breaker" tagged "opened";
after "opened" is completed, set load "01_1" input "P" to 80;

// Two loads in one statement: the first one has taken the value when the second one fails, and the event says so
after 4 seconds, set load ["02_1", "03_1"] input "P" to 120;

when load "01_1" output "P" > 200, open switch "04_1_breaker";

// A ramp on two loads whose third step fails on the second load stops there: the steps before it are applied, and the
// event says that the first load got that last step
at [6 seconds, 9 seconds] with law linear, set load ["11_1", "12_1"] input "P" from 200 to 230;

after 8 seconds, set load "05_1" input "P" to 90;
