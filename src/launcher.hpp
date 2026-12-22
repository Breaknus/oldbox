#pragma once

namespace oldbox {
// Runs the SDL game library / launcher.  Called by main() when oldbox is
// started without command-line arguments (or with --launcher).  Returns the
// process exit code; when the user starts a game the emulator child process
// has already been spawned and the launcher exits.
int run_launcher(int argc, char** argv);
} // namespace oldbox
