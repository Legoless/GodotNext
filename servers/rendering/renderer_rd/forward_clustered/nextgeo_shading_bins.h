/**************************************************************************/
/*  nextgeo_shading_bins.h                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/math/math_funcs.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/templates/local_vector.h"
#include "core/typedefs.h"

// GodotNext: nextgeo_shading_bins (#158, plan §21.4 N7, GN-11, N3).
//
// The CPU side of the material shading bins. After visibility export, shading_binning.glsl reads the
// R32 visibility ID of every pixel, finds the pixel's bucket in the bucket table and the bucket's
// shading bin in the per-bucket bin words, counts the bin's pixels per 8x8 tile in shared memory and then globally, takes an
// exclusive prefix sum over the bins and scatters packed 16+16-bit pixel coordinates into one list,
// so each bin's pixels are contiguous and each tile's pixels of a bin stay together. Each bin then
// shades through one indirect dispatch of its material's Stage A or Stage B resolve compiled as compute
// (nextgeo/resolve_compute.glsl), 64 pixels per workgroup. shaders/nextgeo/shading_bins_inc.glsl holds
// the same constants and layouts; test_nextgeo_shading_bins.cpp pins them and checks the reference
// below. The v2.4 8x8 tile quads (resolve_classify.glsl) stay for the materials the compute form
// rejects, for views whose targets it cannot write, and as the A/B baseline.
namespace RendererRD {

// rendering/nextgeo/shading_path. Auto keeps tile quads through the build; GN-11 decides compute bins per
// GPU class in PQ (§22) and the choice is recorded in Appendix A.
enum NextGeoShadingPath : uint32_t {
	NEXTGEO_SHADING_PATH_AUTO,
	NEXTGEO_SHADING_PATH_COMPUTE_BINS,
	NEXTGEO_SHADING_PATH_TILE_QUADS,
	NEXTGEO_SHADING_PATH_MAX,
};

inline bool nextgeo_shading_path_wants_compute(NextGeoShadingPath p_path) {
	return p_path == NEXTGEO_SHADING_PATH_COMPUTE_BINS;
}

// Why a stage, or a material within it, keeps the tile quads.
enum NextGeoShadingReason : uint32_t {
	NEXTGEO_SHADING_REASON_NONE, // Shaded by compute bins.
	NEXTGEO_SHADING_REASON_SETTING, // shading_path is tile_quads, or auto during the build.
	NEXTGEO_SHADING_REASON_NO_STORAGE, // An output target of the stage cannot be written with imageStore.
	NEXTGEO_SHADING_REASON_VRS, // Variable-rate shading: compute shades every pixel.
	NEXTGEO_SHADING_REASON_COMPUTE_REJECTED, // The material's compute form is rejected (see below).
	NEXTGEO_SHADING_REASON_MAX,
};

inline const char *nextgeo_shading_reason_name(NextGeoShadingReason p_reason) {
	switch (p_reason) {
		case NEXTGEO_SHADING_REASON_NONE:
			return "NONE";
		case NEXTGEO_SHADING_REASON_SETTING:
			return "SETTING";
		case NEXTGEO_SHADING_REASON_NO_STORAGE:
			return "NO_STORAGE";
		case NEXTGEO_SHADING_REASON_VRS:
			return "VRS";
		case NEXTGEO_SHADING_REASON_COMPUTE_REJECTED:
			return "COMPUTE_REJECTED";
		default:
			return "UNKNOWN";
	}
}

// What decides whether a material has a compute form: ShaderData's usage flags.
struct NextGeoShadingFacts {
	bool discard = false; // discard in fragment(), light() or a function they call
	bool light_discard = false; // discard in light() or a function light() calls (#321 Part 2)
	bool function_discard = false; // discard in a helper function called from fragment() (#321 Part 2)
	bool alpha_test = false; // ALPHA_SCISSOR_THRESHOLD or ALPHA_HASH_SCALE
	bool alpha_antialiasing = false; // ALPHA_ANTIALIASING_EDGE or ALPHA_TEXTURE_COORDINATE
	bool depth_prepass_alpha = false; // render_mode depth_prepass_alpha
	bool writes_depth = false; // DEPTH (gl_FragDepth); such materials already keep the legacy path
	bool programmable_raster = false; // Material routes through a programmable raster bin (#155, #321 Part 2)
};

// A compute shader has no discard and no depth output, so the compute form rejects materials with
// alpha antialiasing, depth_prepass_alpha, DEPTH writes, light() discard, helper-function discard,
// or non-programmable discard/alpha_test. Masked materials whose coverage was already decided in
// a programmable raster bin (#155) shade in compute without repeating the alpha test (#321 Part 2).
inline bool nextgeo_shading_compute_rejects(const NextGeoShadingFacts &p_facts) {
	if (p_facts.alpha_antialiasing || p_facts.depth_prepass_alpha || p_facts.writes_depth) {
		return true;
	}
	if (p_facts.light_discard || p_facts.function_discard) {
		return true;
	}
	if (!p_facts.programmable_raster && (p_facts.discard || p_facts.alpha_test)) {
		return true;
	}
	return false;
}

// One shading-bin word per bucket, made by NextGeoResolve::bin() each frame: the bucket's own index when
// its material shades in compute, or NEXTGEO_SHADING_BIN_NONE (tile quads). A pixel's bucket comes from
// the bucket table the tile quads already read, so the binning adds no per-(instance, surface) table.
// The bin key is the bucket key: (material, shader version, shading specialization). A material's
// parameters bind per dispatch, so a bin holds one material, as #155's programmable raster bins do,
// and bin i is bucket i.
static constexpr uint32_t NEXTGEO_SHADING_BIN_NONE = 0xFFFFFFFFu;
// Pixels per shading workgroup, and the width the indirect dispatches fold at (the portable limit of a
// dispatch dimension is 65535 workgroups; a full-screen bin at 3840x2160 needs 129600).
static constexpr uint32_t NEXTGEO_SHADING_GROUP_SIZE = 64u;
static constexpr uint32_t NEXTGEO_SHADING_DISPATCH_WIDTH = 32768u;
static constexpr uint32_t NEXTGEO_SHADING_TILE_SIZE = 8u;
// The bin state buffer: per bin, uvec4 (count, offset, scatter cursor, unused). The bin-count buffer
// #157's stats and visualization read.
static constexpr uint32_t NEXTGEO_SHADING_BIN_STATE_WORDS = 4u;
static constexpr uint32_t NEXTGEO_SHADING_BIN_STATE_COUNT = 0u;
static constexpr uint32_t NEXTGEO_SHADING_BIN_STATE_OFFSET = 1u;
static constexpr uint32_t NEXTGEO_SHADING_BIN_STATE_CURSOR = 2u;
// The indirect-arguments buffer: per bin, uvec4 (x, y, z, unused) workgroups.
static constexpr uint32_t NEXTGEO_SHADING_ARGS_WORDS = 4u;
// Pixel coordinates are packed 16+16 bits, so the internal resolution is capped at 65535 per axis.
static constexpr uint32_t NEXTGEO_SHADING_MAX_EXTENT = 0xFFFFu;

inline uint32_t nextgeo_shading_pack_pixel(uint32_t p_x, uint32_t p_y) {
	return (p_x & 0xFFFFu) | ((p_y & 0xFFFFu) << 16u);
}

inline void nextgeo_shading_unpack_pixel(uint32_t p_packed, uint32_t &r_x, uint32_t &r_y) {
	r_x = p_packed & 0xFFFFu;
	r_y = p_packed >> 16u;
}

// The workgroups of a bin of p_count pixels: ceil(count / 64), folded over y = ceil(groups / 32768) rows
// of x = ceil(groups / y), so a folded dispatch runs fewer than y workgroups past the bin. An empty bin
// dispatches nothing: (0, 0, 1).
inline void nextgeo_shading_dispatch_args(uint32_t p_count, uint32_t r_args[3]) {
	const uint32_t groups = (p_count + NEXTGEO_SHADING_GROUP_SIZE - 1u) / NEXTGEO_SHADING_GROUP_SIZE;
	const uint32_t rows = (groups + NEXTGEO_SHADING_DISPATCH_WIDTH - 1u) / NEXTGEO_SHADING_DISPATCH_WIDTH;
	r_args[0] = rows == 0u ? 0u : (groups + rows - 1u) / rows;
	r_args[1] = rows;
	r_args[2] = 1u;
}

// The bin slot an invocation shades, in a dispatch p_width (its x) workgroups wide; a slot at or past the
// bin's count shades nothing (the tail of the last workgroup, and the folded dispatch's last row). The
// compute form takes p_width from nextgeo_shading_dispatch_args() of the bin's count.
inline uint32_t nextgeo_shading_slot(uint32_t p_group_x, uint32_t p_group_y, uint32_t p_width, uint32_t p_local) {
	return (p_group_y * p_width + p_group_x) * NEXTGEO_SHADING_GROUP_SIZE + p_local;
}

// The CPU reference of shading_binning.glsl: from each pixel's bin (row-major, NEXTGEO_SHADING_BIN_NONE
// for pixels no bin shades), each bin's count, exclusive prefix offset and indirect arguments, and the
// packed pixel list. Tiles are visited in raster order and a tile's pixels of a bin in raster order
// within the tile; on the GPU tiles take their places in a bin in atomic order, so only each tile's run
// and the set of pixels per bin are fixed.
struct NextGeoShadingBinsReference {
	LocalVector<uint32_t> counts;
	LocalVector<uint32_t> offsets;
	LocalVector<uint32_t> args; // NEXTGEO_SHADING_ARGS_WORDS per bin
	LocalVector<uint32_t> pixels;
};

inline void nextgeo_shading_bins_build(const uint32_t *p_pixel_bins, uint32_t p_width, uint32_t p_height, uint32_t p_bin_count, NextGeoShadingBinsReference &r_bins) {
	r_bins.counts.resize(p_bin_count);
	r_bins.offsets.resize(p_bin_count);
	r_bins.args.resize(p_bin_count * NEXTGEO_SHADING_ARGS_WORDS);
	for (uint32_t b = 0; b < p_bin_count; b++) {
		r_bins.counts[b] = 0u;
	}

	// Count (per tile, then globally).
	for (uint32_t i = 0; i < p_width * p_height; i++) {
		const uint32_t bin = p_pixel_bins[i];
		if (bin < p_bin_count) {
			r_bins.counts[bin]++;
		}
	}

	// Exclusive prefix sum and the indirect arguments.
	uint32_t running = 0u;
	for (uint32_t b = 0; b < p_bin_count; b++) {
		r_bins.offsets[b] = running;
		running += r_bins.counts[b];
		uint32_t dispatch[3];
		nextgeo_shading_dispatch_args(r_bins.counts[b], dispatch);
		r_bins.args[b * NEXTGEO_SHADING_ARGS_WORDS + 0u] = dispatch[0];
		r_bins.args[b * NEXTGEO_SHADING_ARGS_WORDS + 1u] = dispatch[1];
		r_bins.args[b * NEXTGEO_SHADING_ARGS_WORDS + 2u] = dispatch[2];
		r_bins.args[b * NEXTGEO_SHADING_ARGS_WORDS + 3u] = 0u;
	}

	// Scatter: tile by tile, each tile's pixels of a bin as one run.
	r_bins.pixels.resize(running);
	LocalVector<uint32_t> cursors;
	cursors.resize(p_bin_count);
	for (uint32_t b = 0; b < p_bin_count; b++) {
		cursors[b] = 0u;
	}
	const uint32_t tiles_x = (p_width + NEXTGEO_SHADING_TILE_SIZE - 1u) / NEXTGEO_SHADING_TILE_SIZE;
	const uint32_t tiles_y = (p_height + NEXTGEO_SHADING_TILE_SIZE - 1u) / NEXTGEO_SHADING_TILE_SIZE;
	for (uint32_t ty = 0; ty < tiles_y; ty++) {
		for (uint32_t tx = 0; tx < tiles_x; tx++) {
			for (uint32_t ly = 0; ly < NEXTGEO_SHADING_TILE_SIZE; ly++) {
				for (uint32_t lx = 0; lx < NEXTGEO_SHADING_TILE_SIZE; lx++) {
					const uint32_t x = tx * NEXTGEO_SHADING_TILE_SIZE + lx;
					const uint32_t y = ty * NEXTGEO_SHADING_TILE_SIZE + ly;
					if (x >= p_width || y >= p_height) {
						continue;
					}
					const uint32_t bin = p_pixel_bins[y * p_width + x];
					if (bin >= p_bin_count) {
						continue;
					}
					r_bins.pixels[r_bins.offsets[bin] + cursors[bin]] = nextgeo_shading_pack_pixel(x, y);
					cursors[bin]++;
				}
			}
		}
	}
}

// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
// Per-material eligibility and compact 2-target G-buffer reference packing/unpacking.
// Buckets that return NEXTGEO_GBUFFER_REASON_NONE write the Stage A G-buffer (24 B/px under
// RB_SCOPE_NEXTGEO) and shade once in Stage B's material-free Forward+ lighting pass. Buckets
// with any non-NONE reason stay on per-bucket forward Stage B unchanged in the same frame.
enum NextGeoGBufferReason : uint32_t {
	NEXTGEO_GBUFFER_REASON_NONE, // Eligible: Stage A writes compact G-buffer, Stage B runs material-free lighting.
	NEXTGEO_GBUFFER_REASON_SETTING, // rendering/nextgeo/gbuffer_resolve is false.
	NEXTGEO_GBUFFER_REASON_CUSTOM_LIGHT, // Custom light() shader function.
	NEXTGEO_GBUFFER_REASON_SSS, // Subsurface scattering (SSS_STRENGTH / sss_mode_skin).
	NEXTGEO_GBUFFER_REASON_TRANSMITTANCE, // Subsurface transmittance (SSS_TRANSMITTANCE_*).
	NEXTGEO_GBUFFER_REASON_CLEARCOAT, // Clearcoat layer (CLEARCOAT / CLEARCOAT_ROUGHNESS).
	NEXTGEO_GBUFFER_REASON_ANISOTROPY, // Anisotropic specular (ANISOTROPY / ANISOTROPY_FLOW).
	NEXTGEO_GBUFFER_REASON_RIM, // Rim lighting (RIM / RIM_TINT).
	NEXTGEO_GBUFFER_REASON_BACKLIGHT, // Backlight / two-sided indirect transmission (BACKLIGHT).
	NEXTGEO_GBUFFER_REASON_BENT_NORMAL, // Bent normal map (BENT_NORMAL_MAP).
	NEXTGEO_GBUFFER_REASON_DIFFUSE_MODE, // Non-standard diffuse mode (diffuse_toon / diffuse_lambert_wrap).
	NEXTGEO_GBUFFER_REASON_SPECULAR_MODE, // Non-standard specular mode (specular_toon / specular_disabled).
	NEXTGEO_GBUFFER_REASON_CUSTOM_FOG, // Custom FOG output in fragment().
	NEXTGEO_GBUFFER_REASON_CUSTOM_RADIANCE, // Custom RADIANCE output in fragment().
	NEXTGEO_GBUFFER_REASON_CUSTOM_IRRADIANCE, // Custom IRRADIANCE output in fragment().
	NEXTGEO_GBUFFER_REASON_LIGHT_VERTEX, // Custom LIGHT_VERTEX override in fragment().
	NEXTGEO_GBUFFER_REASON_SHADOW_TO_OPACITY, // render_mode shadow_to_opacity.
	NEXTGEO_GBUFFER_REASON_LIGHTING_FLAGS, // shadows_disabled / ambient_light_disabled / specular_occlusion_disabled / debug_pssm_splits.
	NEXTGEO_GBUFFER_REASON_VERTEX_LIGHTING, // Per-vertex lighting mode.
	NEXTGEO_GBUFFER_REASON_PREMUL_ALPHA, // Premultiplied alpha output.
	NEXTGEO_GBUFFER_REASON_MAX,
};

inline const char *nextgeo_gbuffer_reason_name(NextGeoGBufferReason p_reason) {
	switch (p_reason) {
		case NEXTGEO_GBUFFER_REASON_NONE:
			return "NONE";
		case NEXTGEO_GBUFFER_REASON_SETTING:
			return "SETTING";
		case NEXTGEO_GBUFFER_REASON_CUSTOM_LIGHT:
			return "CUSTOM_LIGHT";
		case NEXTGEO_GBUFFER_REASON_SSS:
			return "SSS";
		case NEXTGEO_GBUFFER_REASON_TRANSMITTANCE:
			return "TRANSMITTANCE";
		case NEXTGEO_GBUFFER_REASON_CLEARCOAT:
			return "CLEARCOAT";
		case NEXTGEO_GBUFFER_REASON_ANISOTROPY:
			return "ANISOTROPY";
		case NEXTGEO_GBUFFER_REASON_RIM:
			return "RIM";
		case NEXTGEO_GBUFFER_REASON_BACKLIGHT:
			return "BACKLIGHT";
		case NEXTGEO_GBUFFER_REASON_BENT_NORMAL:
			return "BENT_NORMAL";
		case NEXTGEO_GBUFFER_REASON_DIFFUSE_MODE:
			return "DIFFUSE_MODE";
		case NEXTGEO_GBUFFER_REASON_SPECULAR_MODE:
			return "SPECULAR_MODE";
		case NEXTGEO_GBUFFER_REASON_CUSTOM_FOG:
			return "CUSTOM_FOG";
		case NEXTGEO_GBUFFER_REASON_CUSTOM_RADIANCE:
			return "CUSTOM_RADIANCE";
		case NEXTGEO_GBUFFER_REASON_CUSTOM_IRRADIANCE:
			return "CUSTOM_IRRADIANCE";
		case NEXTGEO_GBUFFER_REASON_LIGHT_VERTEX:
			return "LIGHT_VERTEX";
		case NEXTGEO_GBUFFER_REASON_SHADOW_TO_OPACITY:
			return "SHADOW_TO_OPACITY";
		case NEXTGEO_GBUFFER_REASON_LIGHTING_FLAGS:
			return "LIGHTING_FLAGS";
		case NEXTGEO_GBUFFER_REASON_VERTEX_LIGHTING:
			return "VERTEX_LIGHTING";
		case NEXTGEO_GBUFFER_REASON_PREMUL_ALPHA:
			return "PREMUL_ALPHA";
		default:
			return "UNKNOWN";
	}
}

struct NextGeoGBufferFacts {
	bool custom_light = false;
	bool sss = false;
	bool sss_skin = false;
	bool transmittance = false;
	bool clearcoat = false;
	bool anisotropy = false;
	bool rim = false;
	bool backlight = false;
	bool bent_normal_map = false;
	bool diffuse_toon = false;
	bool diffuse_lambert_wrap = false;
	bool specular_toon = false;
	bool specular_disabled = false;
	bool custom_fog = false;
	bool custom_radiance = false;
	bool custom_irradiance = false;
	bool light_vertex = false;
	bool shadow_to_opacity = false;
	bool shadows_disabled = false;
	bool ambient_light_disabled = false;
	bool specular_occlusion_disabled = false;
	bool debug_pssm_splits = false;
	bool vertex_lighting = false;
	bool premul_alpha = false;
};

inline NextGeoGBufferReason nextgeo_gbuffer_reject_reason(const NextGeoGBufferFacts &p_facts) {
	if (p_facts.custom_light) {
		return NEXTGEO_GBUFFER_REASON_CUSTOM_LIGHT;
	}
	if (p_facts.sss || p_facts.sss_skin) {
		return NEXTGEO_GBUFFER_REASON_SSS;
	}
	if (p_facts.transmittance) {
		return NEXTGEO_GBUFFER_REASON_TRANSMITTANCE;
	}
	if (p_facts.clearcoat) {
		return NEXTGEO_GBUFFER_REASON_CLEARCOAT;
	}
	if (p_facts.anisotropy) {
		return NEXTGEO_GBUFFER_REASON_ANISOTROPY;
	}
	if (p_facts.rim) {
		return NEXTGEO_GBUFFER_REASON_RIM;
	}
	if (p_facts.backlight) {
		return NEXTGEO_GBUFFER_REASON_BACKLIGHT;
	}
	if (p_facts.bent_normal_map) {
		return NEXTGEO_GBUFFER_REASON_BENT_NORMAL;
	}
	if (p_facts.diffuse_toon || p_facts.diffuse_lambert_wrap) {
		return NEXTGEO_GBUFFER_REASON_DIFFUSE_MODE;
	}
	if (p_facts.specular_toon || p_facts.specular_disabled) {
		return NEXTGEO_GBUFFER_REASON_SPECULAR_MODE;
	}
	if (p_facts.custom_fog) {
		return NEXTGEO_GBUFFER_REASON_CUSTOM_FOG;
	}
	if (p_facts.custom_radiance) {
		return NEXTGEO_GBUFFER_REASON_CUSTOM_RADIANCE;
	}
	if (p_facts.custom_irradiance) {
		return NEXTGEO_GBUFFER_REASON_CUSTOM_IRRADIANCE;
	}
	if (p_facts.light_vertex) {
		return NEXTGEO_GBUFFER_REASON_LIGHT_VERTEX;
	}
	if (p_facts.shadow_to_opacity) {
		return NEXTGEO_GBUFFER_REASON_SHADOW_TO_OPACITY;
	}
	if (p_facts.shadows_disabled || p_facts.ambient_light_disabled || p_facts.specular_occlusion_disabled || p_facts.debug_pssm_splits) {
		return NEXTGEO_GBUFFER_REASON_LIGHTING_FLAGS;
	}
	if (p_facts.vertex_lighting) {
		return NEXTGEO_GBUFFER_REASON_VERTEX_LIGHTING;
	}
	if (p_facts.premul_alpha) {
		return NEXTGEO_GBUFFER_REASON_PREMUL_ALPHA;
	}
	return NEXTGEO_GBUFFER_REASON_NONE;
}

// Compact G-buffer constants & bit-exact CPU reference matching shaders/nextgeo/nextgeo_gbuffer_inc.glsl.
static constexpr uint32_t NEXTGEO_GBUFFER_FLAG_DIFFUSE_BURLEY = 1u << 0u;
static constexpr uint32_t NEXTGEO_GBUFFER_FLAG_UNSHADED = 1u << 1u;
static constexpr uint32_t NEXTGEO_GBUFFER_FLAG_FOG_DISABLED = 1u << 2u;
static constexpr uint32_t NEXTGEO_GBUFFER_FLAG_VALID = 1u << 7u;
static constexpr uint32_t NEXTGEO_GBUFFER_BYTES_PER_PIXEL = 24u; // RGBA16F (8 B) + RGBA32UI (16 B).

inline Vector2 nextgeo_gbuffer_oct_encode(const Vector3 &p_n) {
	const float inv_l1 = 1.0f / MAX(Math::abs(p_n.x) + Math::abs(p_n.y) + Math::abs(p_n.z), 1e-6f);
	float px = p_n.x * inv_l1;
	float py = p_n.y * inv_l1;
	if (p_n.z < 0.0f) {
		const float ox = (1.0f - Math::abs(py)) * (px >= 0.0f ? 1.0f : -1.0f);
		const float oy = (1.0f - Math::abs(px)) * (py >= 0.0f ? 1.0f : -1.0f);
		px = ox;
		py = oy;
	}
	return Vector2(CLAMP(px, -1.0f, 1.0f), CLAMP(py, -1.0f, 1.0f));
}

inline Vector3 nextgeo_gbuffer_oct_decode(const Vector2 &p_p) {
	float nx = p_p.x;
	float ny = p_p.y;
	float nz = 1.0f - Math::abs(nx) - Math::abs(ny);
	if (nz < 0.0f) {
		const float ox = (1.0f - Math::abs(ny)) * (nx >= 0.0f ? 1.0f : -1.0f);
		const float oy = (1.0f - Math::abs(nx)) * (ny >= 0.0f ? 1.0f : -1.0f);
		nx = ox;
		ny = oy;
	}
	return Vector3(nx, ny, nz).normalized();
}

inline uint32_t nextgeo_gbuffer_pack_oct16(const Vector3 &p_n) {
	const Vector2 oct = nextgeo_gbuffer_oct_encode(p_n);
	const int16_t ix = int16_t(CLAMP(Math::round(oct.x * 32767.0f), -32767.0f, 32767.0f));
	const int16_t iy = int16_t(CLAMP(Math::round(oct.y * 32767.0f), -32767.0f, 32767.0f));
	return uint32_t(uint16_t(ix)) | (uint32_t(uint16_t(iy)) << 16u);
}

inline Vector3 nextgeo_gbuffer_unpack_oct16(uint32_t p_packed) {
	const int16_t ix = int16_t(p_packed & 0xFFFFu);
	const int16_t iy = int16_t((p_packed >> 16u) & 0xFFFFu);
	return nextgeo_gbuffer_oct_decode(Vector2(CLAMP(float(ix) / 32767.0f, -1.0f, 1.0f), CLAMP(float(iy) / 32767.0f, -1.0f, 1.0f)));
}

inline uint32_t nextgeo_gbuffer_pack_oct12_ao_la(const Vector3 &p_geo_normal, float p_ao_light_affect) {
	const Vector2 oct = nextgeo_gbuffer_oct_encode(p_geo_normal);
	const uint32_t ux = uint32_t(CLAMP(Math::round((oct.x * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
	const uint32_t uy = uint32_t(CLAMP(Math::round((oct.y * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
	const uint32_t ua = uint32_t(CLAMP(Math::round(CLAMP(p_ao_light_affect, 0.0f, 1.0f) * 255.0f), 0.0f, 255.0f));
	return ux | (uy << 12u) | (ua << 24u);
}

inline void nextgeo_gbuffer_unpack_oct12_ao_la(uint32_t p_packed, Vector3 &r_geo_normal, float &r_ao_light_affect) {
	const Vector2 oct(
			float(p_packed & 0xFFFu) * (2.0f / 4095.0f) - 1.0f,
			float((p_packed >> 12u) & 0xFFFu) * (2.0f / 4095.0f) - 1.0f);
	r_geo_normal = nextgeo_gbuffer_oct_decode(oct);
	r_ao_light_affect = float((p_packed >> 24u) & 0xFFu) * (1.0f / 255.0f);
}

inline uint32_t nextgeo_gbuffer_pack_rgb9e5(const Vector3 &p_rgb) {
	const float cr = CLAMP(p_rgb.x, 0.0f, 65408.0f);
	const float cg = CLAMP(p_rgb.y, 0.0f, 65408.0f);
	const float cb = CLAMP(p_rgb.z, 0.0f, 65408.0f);
	const float max_c = MAX(cr, MAX(cg, cb));
	if (!(max_c > 0.0f)) {
		return 0u;
	}
	int exp_shared = MAX(-16, int(Math::floor(Math::log2(max_c)))) + 16;
	float denom = Math::pow(2.0f, float(exp_shared - 24));
	const int max_m = int(Math::floor(max_c / denom + 0.5f));
	if (max_m == 512) {
		exp_shared += 1;
		denom *= 2.0f;
	}
	const uint32_t rm = uint32_t(CLAMP(int(Math::floor(cr / denom + 0.5f)), 0, 511));
	const uint32_t gm = uint32_t(CLAMP(int(Math::floor(cg / denom + 0.5f)), 0, 511));
	const uint32_t bm = uint32_t(CLAMP(int(Math::floor(cb / denom + 0.5f)), 0, 511));
	const uint32_t eu = uint32_t(CLAMP(exp_shared, 0, 31));
	return rm | (gm << 9u) | (bm << 18u) | (eu << 27u);
}

inline Vector3 nextgeo_gbuffer_unpack_rgb9e5(uint32_t p_packed) {
	if (p_packed == 0u) {
		return Vector3();
	}
	const int exp_shared = int(p_packed >> 27u);
	const float scale = Math::pow(2.0f, float(exp_shared - 24));
	return Vector3(
				   float(p_packed & 0x1FFu),
				   float((p_packed >> 9u) & 0x1FFu),
				   float((p_packed >> 18u) & 0x1FFu)) *
			scale;
}

inline uint32_t nextgeo_gbuffer_pack_w(float p_metallic, float p_specular, float p_ao, uint32_t p_flags) {
	const uint32_t um = uint32_t(CLAMP(Math::round(CLAMP(p_metallic, 0.0f, 1.0f) * 255.0f), 0.0f, 255.0f));
	const uint32_t us = uint32_t(CLAMP(Math::round(CLAMP(p_specular, 0.0f, 1.0f) * 255.0f), 0.0f, 255.0f));
	const uint32_t ua = uint32_t(CLAMP(Math::round(CLAMP(p_ao, 0.0f, 1.0f) * 255.0f), 0.0f, 255.0f));
	return um | (us << 8u) | (ua << 16u) | ((p_flags & 0xFFu) << 24u);
}

inline void nextgeo_gbuffer_unpack_w(uint32_t p_packed, float &r_metallic, float &r_specular, float &r_ao, uint32_t &r_flags) {
	r_metallic = float(p_packed & 0xFFu) * (1.0f / 255.0f);
	r_specular = float((p_packed >> 8u) & 0xFFu) * (1.0f / 255.0f);
	r_ao = float((p_packed >> 16u) & 0xFFu) * (1.0f / 255.0f);
	r_flags = (p_packed >> 24u) & 0xFFu;
}

} // namespace RendererRD
