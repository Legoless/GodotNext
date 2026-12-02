#[vertex]

#version 450

// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
// Fullscreen triangle for the single material-free Stage B Forward+ lighting pass over Stage A's
// compact material G-buffer.

void main() {
	vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
	gl_Position = vec4(pos, 0.0, 1.0);
}

#[fragment]

// clang-format off
#include_stage "../forward_clustered/scene_forward_clustered.glsl" fragment
// clang-format on
