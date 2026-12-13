// M0 evaluation test case, mapped to Slice.
//
// Target signature: int Measure(int channel, ref double gain, out string unit)
// Slice has out parameters but no in/out (ref) parameters, so the ref parameter
// becomes an in parameter plus an out parameter.

module Eval
{
    interface Device
    {
        /// Returns 0, newGain = gain * 1.1 and unit = "mV".
        int measure(int channel, double gain, out double newGain, out string unit);
    }
}
