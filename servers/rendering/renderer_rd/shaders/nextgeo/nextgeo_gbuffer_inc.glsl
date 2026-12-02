// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
// Shared compact 2-target G-buffer packing/unpacking for NextGeo Stage A -> material-free Stage B:
//   GBUFFER_0 (R16G16B16A16_SFLOAT, 8 B/px): albedo.rgb (fp16) + post-decal roughness (fp16)
//   GBUFFER_1 (R32G32B32A32_UINT, 16 B/px):
//     .x: oct16(normal)                 (post-decal view-space shading normal, snorm2x16)
//     .y: oct12(geo_normal) | ao_la<<24 (12b+12b geometric normal + 8b ao_light_affect)
//     .z: rgb9e5(emission)              (non-negative HDR emission, 9-bit mantissa + 5-bit exp)
//     .w: metallic | specular<<8 | ao<<16 | flags<<24
// Kept bit-identical to the C++ reference in nextgeo_shading_bins.h (tested by test_nextgeo_shading_bins.cpp).

const uint NEXTGEO_GBUFFER_FLAG_DIFFUSE_BURLEY = 1u << 0u;
const uint NEXTGEO_GBUFFER_FLAG_UNSHADED = 1u << 1u;
const uint NEXTGEO_GBUFFER_FLAG_FOG_DISABLED = 1u << 2u;
const uint NEXTGEO_GBUFFER_FLAG_VALID = 1u << 7u;

vec2 nextgeo_gbuffer_oct_encode(vec3 p_n) {
	float inv_l1 = 1.0 / max(abs(p_n.x) + abs(p_n.y) + abs(p_n.z), 1e-6);
	vec2 p = p_n.xy * inv_l1;
	if (p_n.z < 0.0) {
		p = (1.0 - abs(p.yx)) * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
	}
	return clamp(p, vec2(-1.0), vec2(1.0));
}

vec3 nextgeo_gbuffer_oct_decode(vec2 p_p) {
	vec3 n = vec3(p_p.x, p_p.y, 1.0 - abs(p_p.x) - abs(p_p.y));
	if (n.z < 0.0) {
		n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

uint nextgeo_gbuffer_pack_oct16(vec3 p_n) {
	return packSnorm2x16(nextgeo_gbuffer_oct_encode(p_n));
}

vec3 nextgeo_gbuffer_unpack_oct16(uint p_packed) {
	return nextgeo_gbuffer_oct_decode(unpackSnorm2x16(p_packed));
}

uint nextgeo_gbuffer_pack_oct12_ao_la(vec3 p_geo_normal, float p_ao_light_affect) {
	vec2 oct = nextgeo_gbuffer_oct_encode(p_geo_normal);
	uint ux = uint(clamp(round((oct.x * 0.5 + 0.5) * 4095.0), 0.0, 4095.0));
	uint uy = uint(clamp(round((oct.y * 0.5 + 0.5) * 4095.0), 0.0, 4095.0));
	uint ua = uint(clamp(round(clamp(p_ao_light_affect, 0.0, 1.0) * 255.0), 0.0, 255.0));
	return ux | (uy << 12u) | (ua << 24u);
}

void nextgeo_gbuffer_unpack_oct12_ao_la(uint p_packed, out vec3 r_geo_normal, out float r_ao_light_affect) {
	vec2 oct = vec2(
			float(p_packed & 0xFFFu) * (2.0 / 4095.0) - 1.0,
			float((p_packed >> 12u) & 0xFFFu) * (2.0 / 4095.0) - 1.0);
	r_geo_normal = nextgeo_gbuffer_oct_decode(oct);
	r_ao_light_affect = float((p_packed >> 24u) & 0xFFu) * (1.0 / 255.0);
}

uint nextgeo_gbuffer_pack_rgb9e5(vec3 p_rgb) {
	vec3 c = clamp(p_rgb, vec3(0.0), vec3(65408.0));
	float max_c = max(c.r, max(c.g, c.b));
	if (!(max_c > 0.0)) {
		return 0u;
	}
	int exp_shared = max(-16, int(floor(log2(max_c)))) + 16;
	float denom = exp2(float(exp_shared - 24));
	int max_m = int(floor(max_c / denom + 0.5));
	if (max_m == 512) {
		exp_shared += 1;
		denom *= 2.0;
	}
	uint rm = uint(clamp(int(floor(c.r / denom + 0.5)), 0, 511));
	uint gm = uint(clamp(int(floor(c.g / denom + 0.5)), 0, 511));
	uint bm = uint(clamp(int(floor(c.b / denom + 0.5)), 0, 511));
	uint eu = uint(clamp(exp_shared, 0, 31));
	return rm | (gm << 9u) | (bm << 18u) | (eu << 27u);
}

vec3 nextgeo_gbuffer_unpack_rgb9e5(uint p_packed) {
	if (p_packed == 0u) {
		return vec3(0.0);
	}
	int exp_shared = int(p_packed >> 27u);
	float scale = exp2(float(exp_shared - 24));
	return vec3(
				   float(p_packed & 0x1FFu),
				   float((p_packed >> 9u) & 0x1FFu),
				   float((p_packed >> 18u) & 0x1FFu)) *
			scale;
}

uint nextgeo_gbuffer_pack_w(float p_metallic, float p_specular, float p_ao, uint p_flags) {
	uint um = uint(clamp(round(clamp(p_metallic, 0.0, 1.0) * 255.0), 0.0, 255.0));
	uint us = uint(clamp(round(clamp(p_specular, 0.0, 1.0) * 255.0), 0.0, 255.0));
	uint ua = uint(clamp(round(clamp(p_ao, 0.0, 1.0) * 255.0), 0.0, 255.0));
	return um | (us << 8u) | (ua << 16u) | ((p_flags & 0xFFu) << 24u);
}

void nextgeo_gbuffer_unpack_w(uint p_packed, out float r_metallic, out float r_specular, out float r_ao, out uint r_flags) {
	r_metallic = float(p_packed & 0xFFu) * (1.0 / 255.0);
	r_specular = float((p_packed >> 8u) & 0xFFu) * (1.0 / 255.0);
	r_ao = float((p_packed >> 16u) & 0xFFu) * (1.0 / 255.0);
	r_flags = (p_packed >> 24u) & 0xFFu;
}
