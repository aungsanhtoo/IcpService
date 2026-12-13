// device_api.hpp - the methods of the sample "device" service, shared by server and client.
//
// One definition per method: name, version and parameters with their directions. Both
// sides compile against this header, so a change on one side without the other shows
// up as a clear "signature mismatch" error instead of wrong data.
#pragma once

#include "icp.hpp"

#include <string>

// A result struct. Its name must be the same in every language that uses it.
struct MoveResult {
  int code = 0;          // 0 = reached the target
  double position = 0;   // final position in mm
  MSGPACK_DEFINE(code, position);
};
ICP_STRUCT_NAME(MoveResult, "MoveResult");

namespace device {

// int Measure(int channel, ref double gain, out string unit)   (report Section 22.5)
//   channel  in      which input to read
//   gain     in/out  requested gain; the device returns the gain it actually used
//   unit     out     unit of the returned value
//   returns          the measured value in 'unit'
inline const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> Measure{
    "Measure", 1, {"channel", "gain", "unit"}};

// MoveResult MoveTo(double target, double speed)   (report Section 24.3)
inline const icp::Method<MoveResult(double, double)> MoveTo{"MoveTo", 1, {"target", "speed"}};

}  // namespace device
