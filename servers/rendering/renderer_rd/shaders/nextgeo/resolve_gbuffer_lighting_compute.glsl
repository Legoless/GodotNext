#[compute]

// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
// Compute form (8x8 workgroups over the render region) of the single material-free Stage B Forward+
// lighting pass over Stage A's compact material G-buffer.

// clang-format off
#include_stage "../forward_clustered/scene_forward_clustered.glsl" fragment
// clang-format on
