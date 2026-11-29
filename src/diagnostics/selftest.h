#pragma once

#include <string>

// The in-game self-test.
//
// "The DLL loaded" is not evidence that the inventory pipeline works; every
// build has shipped unverified and the only way to know has been to play a
// match. This runs the pipeline against the running client instead: it creates
// items of three different kinds in the local cache, reads their identity back
// the way CS2 will, writes a Storage Unit's count, and takes everything out
// again - logging one `[selftest] PASS|FAIL <step>` line per step.
//
// A file dropped next to the status records starts a pass:
//
//   %LOCALAPPDATA%\n1ssan\status\selftest.request
//
// (`tools\run-selftest.ps1` writes it.) The pass deletes the request first, so a
// crash mid-test cannot loop, and writes the same lines to `selftest.result`
// where the Launcher and the Armory's diagnostics can read them.
namespace SelfTest
{
    void Initialize(const std::string& statusDirectory);

    // The Armory main thread. Runs a requested pass once the inventory is
    // ready; does nothing otherwise, and nothing in a match (the caller gates
    // that). Never throws out: every step is isolated.
    void Tick();
}
