#[vertex]

#version 450

#VERSION_DEFINES

// GodotNext: nextgeo_resolve (#321). Full-screen pass converting the R32_UINT per-pixel
// material bucket image written by resolve_classify.glsl into a D16_UNORM or D32_SFLOAT
// material-depth target so Stage A and Stage B tile quads reject wrong-bucket and empty
// fragments via hardware EQUAL early-Z without touching scene depth.

void main() {
	vec2 base = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
	gl_Position = vec4(base * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450
#extension GL_EXT_samplerless_texture_functions : enable

#VERSION_DEFINES

layout(push_constant, std430) uniform PushParams {
	uint bucket_count;
	uint use_d16;
	uint pad0;
	uint pad1;
}
params;

layout(set = 0, binding = 0) uniform utexture2D material_bucket_tex;

void main() {
	uint bucket = texelFetch(material_bucket_tex, ivec2(gl_FragCoord.xy), 0).r;
	if (bucket < params.bucket_count) {
		gl_FragDepth = params.use_d16 != 0u ? (float(bucket + 1u) / 65535.0) : (float(bucket + 1u) * (1.0 / 16777216.0));
	} else {
		gl_FragDepth = 0.0;
	}
}
