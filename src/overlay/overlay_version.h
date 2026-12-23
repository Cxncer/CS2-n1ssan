#pragma once

// n1ssan-dll / src/overlay/overlay_version.h
//
// The build stamp drawn in the bottom-right corner while the runtime is in Beta,
// so a screenshot or a report names the exact build being looked at.
//
// Scheme: Beta.Build.vMAJOR.MINOR.PATCH (matches the workspace VERSION file).
// This is the only place the number lives; the overlay reads it, and the log
// records it at start-up.
inline constexpr const char* kOverlayVersion = "Beta.Build.v1.0.5";
