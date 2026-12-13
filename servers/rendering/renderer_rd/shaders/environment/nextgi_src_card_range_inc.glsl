// D6 candidate range (first, end, group tag), relative to the card set. Stage-2 cards are sorted
// by (cluster group, axis). Each proxy triangle stores a 16-bit group in the arena.
#ifndef NEXTGI_SRC_CARD_RANGE_INC_GLSL
#define NEXTGI_SRC_CARD_RANGE_INC_GLSL

uvec3 nextgi_src_card_range(NextGICardSet p_set, NextGISurfaceRecord p_surface, uint p_primitive, uint p_chunk) {
	if (p_primitive >= p_surface.triangle_count || (p_surface.flags & 4u) != 0u) {
		return uvec3(0u); // Outside-mask surface with no cards, or an invalid triangle.
	}
	if ((p_surface.flags & 2u) == 0u) {
		return uvec3(0u, p_set.card_count, 0u); // Legacy clustered cards.
	}
	uint group_byte = (p_surface.flags & ~15u) + p_primitive * 2u;
	uint word = NEXTGI_SRC_GROUP_WORD(p_chunk, group_byte & ~3u);
	uint target = (((group_byte & 2u) != 0u) ? word >> 16u : word & 0xFFFFu) + 1u;
	uint lo = 0u;
	uint hi = p_set.card_count;
	for (uint step = 0u; lo < hi && step < 20u; step++) {
		uint mid = lo + ((hi - lo) >> 1u);
		if (uint(NEXTGI_SRC_CARD_TAG(p_set.first_card + mid) + 0.5) < target) {
			lo = mid + 1u;
		} else {
			hi = mid;
		}
	}
	// The caller reads each candidate card once, stopping at the first different tag.
	return uvec3(lo, min(lo + 6u, p_set.card_count), target);
}

#endif // NEXTGI_SRC_CARD_RANGE_INC_GLSL
