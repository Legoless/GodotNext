#[compute]

#version 450

#VERSION_DEFINES

// Equal intervals in log luminance cover the scene before filmic tone mapping.
const uint BIN_COUNT = 256u;
const float BINS_PER_STOP = 8.0;
const float MIN_STOP = -16.0;

layout(push_constant, std430) uniform Params {
	uvec2 source_size;
	uint weight;
	uint reset;
	float min_luminance;
	float max_luminance;
	float exposure_adjust;
	uint pad;
}
params;

#ifdef BUILD_HISTOGRAM
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D source_texture;
layout(set = 0, binding = 1, std430) restrict buffer Histogram {
	uint counts[];
}
histogram;

shared uint bins[BIN_COUNT];

void main() {
	uint lane = gl_LocalInvocationIndex;
	bins[lane] = 0u;
	barrier();

	uvec2 pixel = gl_GlobalInvocationID.xy;
	if (all(lessThan(pixel, params.source_size))) {
		vec3 rgb = max(texelFetch(source_texture, ivec2(pixel), 0).rgb, vec3(0.0));
		float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
		float bin = clamp((log2(max(y, exp2(MIN_STOP))) - MIN_STOP) * BINS_PER_STOP, 0.0, float(BIN_COUNT - 1u));
		// Split between neighbors to avoid a whole-bin jump as a large
		// uniform surface changes brightness. Every pixel has equal mass.
		uint low = uint(bin);
		uint upper_weight = uint(fract(bin) * float(params.weight) + 0.5);
		atomicAdd(bins[low], params.weight - upper_weight);
		if (upper_weight > 0u) {
			atomicAdd(bins[low + 1u], upper_weight);
		}
	}
	barrier();
	if (bins[lane] > 0u) {
		atomicAdd(histogram.counts[lane], bins[lane]);
	}
}
#else
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, std430) restrict readonly buffer Histogram {
	uint counts[];
}
histogram;
layout(set = 0, binding = 1) uniform sampler2D prev_luminance;
layout(r32f, set = 0, binding = 2) uniform restrict writeonly image2D dest_luminance;

void main() {
	// Trim equal tails in pixel count, including partial boundary bins.
	float mass = float(params.source_size.x * params.source_size.y * params.weight);
	float low = mass * 0.1;
	float high = mass * 0.9;
	uint cumulative = 0u;
	float sum = 0.0;
	for (uint i = 0u; i < BIN_COUNT; i++) {
		float start = float(cumulative);
		cumulative += histogram.counts[i];
		float retained = max(0.0, min(high, float(cumulative)) - max(low, start));
		sum += retained * float(i);
	}
	float target = exp2(MIN_STOP + sum / ((high - low) * BINS_PER_STOP));
	if (params.reset == 0u) {
		float previous = texelFetch(prev_luminance, ivec2(0), 0).r;
		target = mix(previous, target, clamp(params.exposure_adjust, 0.0, 1.0));
	}
	imageStore(dest_luminance, ivec2(0), vec4(clamp(target, params.min_luminance, params.max_luminance)));
}
#endif
