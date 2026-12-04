#pragma once

// Magic Leap device-side commands, reverse engineered from the Windows mldb 0.98.30 client.
// Returns true if argv[0] named a Magic Leap command; its exit status is stored in *exit_code.
bool mldb_dispatch(int argc, const char** argv, int* exit_code);

extern const char* const kMldbHelp;
