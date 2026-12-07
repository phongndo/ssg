#pragma once

// libssg: all of ssg but `main`. The binary is src/main.cpp, which hands its
// arguments here; anything else can embed ssg the same way.

namespace ssg {

// Runs the ssg command line (`ssg help` lists it) and returns the process exit
// code: `ssg daemon` runs the window manager, everything else is a client.
int run(int argc, char** argv);

}  // namespace ssg
