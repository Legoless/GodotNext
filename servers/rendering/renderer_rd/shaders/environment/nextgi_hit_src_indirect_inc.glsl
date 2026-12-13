#define NEXTGI_SRC_GROUP_WORD(chunk, offset) nextgi_hit_chunk_uint(chunk, offset)
#define NEXTGI_SRC_CARD_TAG(index) hit_check_cards.data[index].origin.w
#include "nextgi_src_card_range_inc.glsl"
#undef NEXTGI_SRC_GROUP_WORD
#undef NEXTGI_SRC_CARD_TAG

// D6 SRC indirect irradiance lookup at a hit point. Returns true when a valid covered SRC card texel is found.
bool hl_src_indirect_lookup(uvec3 p_hit_ids, vec3 p_world_pos, vec3 p_world_normal, out vec3 r_irradiance) {
	r_irradiance = vec3(0.0);
	if ((hit_light_params.counts1.w & NEXTGI_HL_PARAM_FLAG_SRC_INDIRECT) == 0u) {
		return false;
	}
	NextGIInstanceRecord rec;
	if (!nextgi_hit_fetch_record(p_hit_ids.z, p_hit_ids.x, rec)) {
		return false;
	}
	if (rec.card_set == 0xFFFFFFFFu || rec.page_table == 0xFFFFFFFFu || (rec.page_table & 0x80000000u) != 0u) {
		return false;
	}
	mat3 basis = mat3(
			vec3(rec.object_to_world[0], rec.object_to_world[4], rec.object_to_world[8]),
			vec3(rec.object_to_world[1], rec.object_to_world[5], rec.object_to_world[9]),
			vec3(rec.object_to_world[2], rec.object_to_world[6], rec.object_to_world[10]));
	float det = determinant(basis);
	if (abs(det) < 1e-8) {
		return false;
	}
	vec3 origin = vec3(rec.object_to_world[3], rec.object_to_world[7], rec.object_to_world[11]);
	vec3 object_pos = inverse(basis) * (p_world_pos - origin);
	vec3 object_normal = normalize(transpose(basis) * p_world_normal);

	NextGICardSet card_set = hit_light_card_sets.data[rec.card_set];
	NextGISurfaceRecord surface = hit_surface_records.data[rec.surface_base + p_hit_ids.x];
	uvec3 range = nextgi_src_card_range(card_set, surface, p_hit_ids.y, rec.arena_chunk);
	bool stage2 = (surface.flags & 2u) != 0u;
	float best_align = stage2 ? 0.0 : -2.0;
	vec3 best_irr = vec3(0.0);
	bool found = false;
	for (uint i = range.x; i < range.y; i++) {
		NextGICard card = hit_check_cards.data[card_set.first_card + i];
		if (range.z != 0u && uint(card.origin.w + 0.5) != range.z) {
			break;
		}
		vec3 rel = object_pos - card.origin.xyz;
		float u = dot(rel, card.axis_u.xyz);
		float v = dot(rel, card.axis_v.xyz);
		if (abs(u) > card.axis_u.w || abs(v) > card.axis_v.w) {
			continue;
		}
		float depth = -dot(rel, card.axis_n.xyz);
		float align = dot(object_normal, card.axis_n.xyz);
		vec2 card_size = max(vec2(card.atlas_rect.zw), vec2(1.0));
		vec2 texel = vec2((u / max(card.axis_u.w, 1e-5)) * 0.5 + 0.5, (v / max(card.axis_v.w, 1e-5)) * 0.5 + 0.5) * card_size;
		ivec2 mat_coord = ivec2(card.atlas_rect.xy) + ivec2(clamp(texel, vec2(0.0), card_size - 1.0));
		float card_depth = texelFetch(hit_check_depth, mat_coord, 0).r;
		float texel_extent = stage2 ? max(2.0 * card.axis_u.w / card_size.x, 2.0 * card.axis_v.w / card_size.y) : 0.02;
		if (!(card_depth > 0.0 && abs(card_depth - depth) <= 2.0 * max(card_set.texel_size, texel_extent))) {
			continue;
		}
		uint page_index = rec.page_table + i;
		if (page_index >= hit_light_params.counts1.z) {
			continue;
		}
		uvec2 page = hit_light_page_rects.data[page_index];
		if (page.y == 0u) {
			continue;
		}
		uvec2 page_origin = uvec2(page.x & 0xFFFFu, page.x >> 16u);
		uvec2 page_size = max(uvec2(page.y & 0xFFFFu, page.y >> 16u), uvec2(1u));
		ivec2 rad_coord = ivec2(page_origin) + ivec2(clamp(texel / card_size * vec2(page_size), vec2(0.0), vec2(page_size) - 1.0));
		if (align > best_align) {
			best_align = align;
			best_irr = texelFetch(hit_light_src_indirect, rad_coord / 8, 0).rgb;
			found = true;
		}
	}
	if (found) {
		r_irradiance = best_irr;
		return true;
	}
	return false;
}
