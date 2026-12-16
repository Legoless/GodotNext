// GodotNext: the translucency mark, lighting volume and forward fallback must
// agree on a single toroidal SH probe. See nextgi_translucency_probe_index().
#ifndef NEXTGI_WRC_GRID_INC_GLSL
#define NEXTGI_WRC_GRID_INC_GLSL

// Each 16^3 clipmap covers eight probe spacings on either side of the camera.
// The boundary itself still belongs to the finer level.
uint nextgi_wrc_volume_level(float dist, bool lite) {
	uint level = dist > 32.0 ? 3u : (dist > 16.0 ? 2u : (dist > 8.0 ? 1u : 0u));
	return min(level + uint(lite), 3u);
}

ivec3 nextgi_wrc_volume_cell(vec3 world, vec4 origin_spacing, float dist, bool lite) {
	uint level = nextgi_wrc_volume_level(dist, lite);
	float spacing = origin_spacing.w * float(1u << level);
	ivec3 origin_cell = ivec3(floor(origin_spacing.xyz / spacing));
	vec3 level_origin = vec3(origin_cell) * spacing;
	// Probe centers are offset by 7.5. Break half-way ties toward the
	// positive cell explicitly, just like the CPU's nearest-probe lookup.
	ivec3 logical_cell = clamp(ivec3(floor((world - level_origin) / spacing + 8.0)), ivec3(0), ivec3(15));
	ivec3 cell = (origin_cell + logical_cell) & ivec3(15);
	cell.z += int(level) * 16;
	return cell;
}

#endif // NEXTGI_WRC_GRID_INC_GLSL
