/**************************************************************************/
/*  rendering_device_driver_d3d12.cpp                                     */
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

#include "rendering_device_driver_d3d12.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "drivers/d3d12/d3d12_hooks.h"
#include "drivers/d3d12/rendering_context_driver_d3d12.h"
#include "servers/rendering/rendering_device_bindless.h" // GodotNext: rd_bindless (#176).
#include "servers/rendering/rendering_device_rt_pipeline.h" // GodotNext: d3d12_rt_pipelines (#121).

#include <drivers/d3d12/godot_d3d12ma.h>
#include <drivers/d3d12/godot_nir.h>
#include <dxgi1_6.h>

#if !defined(_MSC_VER)
#include <thirdparty/directx_headers/include/dxguids/dxguids.h>

#include <guiddef.h>
#endif

using Microsoft::WRL::ComPtr;

// Mesa may define this.
#ifdef UNUSED
#undef UNUSED
#endif

#ifdef PIX_ENABLED
#if defined(__GNUC__)
#define _MSC_VER 1800
#endif
#define USE_PIX
#include <WinPixEventRuntime/pix3.h>
#if defined(__GNUC__)
#undef _MSC_VER
#endif
#endif

// Runs constant sanity checks on the structure of the descriptor heap pools to catch implementation errors.
#define D3D12_DESCRIPTOR_HEAP_VERIFICATION 0

// Tracks additional information and prints information about the allocation of descriptor heaps.
#define D3D12_DESCRIPTOR_HEAP_VERBOSE 0

static const D3D12_RANGE VOID_RANGE = {};

static const uint32_t MAX_DYNAMIC_BUFFERS = 8u; // Minimum guaranteed by Vulkan.

/*****************/
/**** GENERIC ****/
/*****************/

// NOTE: RD's packed format names are reversed in relation to DXGI's; e.g.:.
// - DATA_FORMAT_A8B8G8R8_UNORM_PACK32 -> DXGI_FORMAT_R8G8B8A8_UNORM (packed; note ABGR vs. RGBA).
// - DATA_FORMAT_B8G8R8A8_UNORM -> DXGI_FORMAT_B8G8R8A8_UNORM (not packed; note BGRA order matches).
// TODO: Add YUV formats properly, which would require better support for planes in the RD API.

const RenderingDeviceDriverD3D12::D3D12Format RenderingDeviceDriverD3D12::RD_TO_D3D12_FORMAT[RDD::DATA_FORMAT_MAX] = {
	/* DATA_FORMAT_R4G4_UNORM_PACK8 */ {},
	/* DATA_FORMAT_R4G4B4A4_UNORM_PACK16 */ { DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 2, 3, 0) },
	/* DATA_FORMAT_B4G4R4A4_UNORM_PACK16 */ { DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 2, 1, 0) },
	/* DATA_FORMAT_R5G6B5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM },
	/* DATA_FORMAT_B5G6R5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_R5G5B5A1_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 2, 3, 0) },
	/* DATA_FORMAT_B5G5R5A1_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 2, 1, 0) },
	/* DATA_FORMAT_A1R5G5B5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM },
	/* DATA_FORMAT_R8_UNORM */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM },
	/* DATA_FORMAT_R8_SNORM */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SNORM },
	/* DATA_FORMAT_R8_USCALED */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UINT },
	/* DATA_FORMAT_R8_SSCALED */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT },
	/* DATA_FORMAT_R8_UINT */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UINT },
	/* DATA_FORMAT_R8_SINT */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT },
	/* DATA_FORMAT_R8_SRGB */ {},
	/* DATA_FORMAT_R8G8_UNORM */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM },
	/* DATA_FORMAT_R8G8_SNORM */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SNORM },
	/* DATA_FORMAT_R8G8_USCALED */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UINT },
	/* DATA_FORMAT_R8G8_SSCALED */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT },
	/* DATA_FORMAT_R8G8_UINT */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UINT },
	/* DATA_FORMAT_R8G8_SINT */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT },
	/* DATA_FORMAT_R8G8_SRGB */ {},
	/* DATA_FORMAT_R8G8B8_UNORM */ {},
	/* DATA_FORMAT_R8G8B8_SNORM */ {},
	/* DATA_FORMAT_R8G8B8_USCALED */ {},
	/* DATA_FORMAT_R8G8B8_SSCALED */ {},
	/* DATA_FORMAT_R8G8B8_UINT */ {},
	/* DATA_FORMAT_R8G8B8_SINT */ {},
	/* DATA_FORMAT_R8G8B8_SRGB */ {},
	/* DATA_FORMAT_B8G8R8_UNORM */ {},
	/* DATA_FORMAT_B8G8R8_SNORM */ {},
	/* DATA_FORMAT_B8G8R8_USCALED */ {},
	/* DATA_FORMAT_B8G8R8_SSCALED */ {},
	/* DATA_FORMAT_B8G8R8_UINT */ {},
	/* DATA_FORMAT_B8G8R8_SINT */ {},
	/* DATA_FORMAT_B8G8R8_SRGB */ {},
	/* DATA_FORMAT_R8G8B8A8_UNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM },
	/* DATA_FORMAT_R8G8B8A8_SNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_R8G8B8A8_USCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_R8G8B8A8_SSCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_R8G8B8A8_UINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_R8G8B8A8_SINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_R8G8B8A8_SRGB */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB },
	/* DATA_FORMAT_B8G8R8A8_UNORM */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM },
	/* DATA_FORMAT_B8G8R8A8_SNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_B8G8R8A8_USCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_B8G8R8A8_SSCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_B8G8R8A8_UINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_B8G8R8A8_SINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_B8G8R8A8_SRGB */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB },
	/* DATA_FORMAT_A8B8G8R8_UNORM_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM },
	/* DATA_FORMAT_A8B8G8R8_SNORM_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_A8B8G8R8_USCALED_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_A8B8G8R8_SSCALED_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_A8B8G8R8_UINT_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_A8B8G8R8_SINT_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_A8B8G8R8_SRGB_PACK32 */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB },
	/* DATA_FORMAT_A2R10G10B10_UNORM_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SNORM_PACK32 */ {},
	/* DATA_FORMAT_A2R10G10B10_USCALED_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SSCALED_PACK32 */ {},
	/* DATA_FORMAT_A2R10G10B10_UINT_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SINT_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_UNORM_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM },
	/* DATA_FORMAT_A2B10G10R10_SNORM_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_USCALED_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT },
	/* DATA_FORMAT_A2B10G10R10_SSCALED_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_UINT_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT },
	/* DATA_FORMAT_A2B10G10R10_SINT_PACK32 */ {},
	/* DATA_FORMAT_R16_UNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM },
	/* DATA_FORMAT_R16_SNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SNORM },
	/* DATA_FORMAT_R16_USCALED */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UINT },
	/* DATA_FORMAT_R16_SSCALED */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT },
	/* DATA_FORMAT_R16_UINT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UINT },
	/* DATA_FORMAT_R16_SINT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT },
	/* DATA_FORMAT_R16_SFLOAT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_FLOAT },
	/* DATA_FORMAT_R16G16_UNORM */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM },
	/* DATA_FORMAT_R16G16_SNORM */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SNORM },
	/* DATA_FORMAT_R16G16_USCALED */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT },
	/* DATA_FORMAT_R16G16_SSCALED */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT },
	/* DATA_FORMAT_R16G16_UINT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT },
	/* DATA_FORMAT_R16G16_SINT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT },
	/* DATA_FORMAT_R16G16_SFLOAT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT },
	/* DATA_FORMAT_R16G16B16_UNORM */ {},
	/* DATA_FORMAT_R16G16B16_SNORM */ {},
	/* DATA_FORMAT_R16G16B16_USCALED */ {},
	/* DATA_FORMAT_R16G16B16_SSCALED */ {},
	/* DATA_FORMAT_R16G16B16_UINT */ {},
	/* DATA_FORMAT_R16G16B16_SINT */ {},
	/* DATA_FORMAT_R16G16B16_SFLOAT */ {},
	/* DATA_FORMAT_R16G16B16A16_UNORM */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM },
	/* DATA_FORMAT_R16G16B16A16_SNORM */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SNORM },
	/* DATA_FORMAT_R16G16B16A16_USCALED */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UINT },
	/* DATA_FORMAT_R16G16B16A16_SSCALED */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT },
	/* DATA_FORMAT_R16G16B16A16_UINT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UINT },
	/* DATA_FORMAT_R16G16B16A16_SINT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT },
	/* DATA_FORMAT_R16G16B16A16_SFLOAT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT },
	/* DATA_FORMAT_R32_UINT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_UINT },
	/* DATA_FORMAT_R32_SINT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT },
	/* DATA_FORMAT_R32_SFLOAT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT },
	/* DATA_FORMAT_R32G32_UINT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_UINT },
	/* DATA_FORMAT_R32G32_SINT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT },
	/* DATA_FORMAT_R32G32_SFLOAT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT },
	/* DATA_FORMAT_R32G32B32_UINT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_UINT },
	/* DATA_FORMAT_R32G32B32_SINT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_SINT },
	/* DATA_FORMAT_R32G32B32_SFLOAT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT },
	/* DATA_FORMAT_R32G32B32A32_UINT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_UINT },
	/* DATA_FORMAT_R32G32B32A32_SINT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT },
	/* DATA_FORMAT_R32G32B32A32_SFLOAT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT },
	// GodotNext: rd_atomics64 (#175). Storage-image UAVs only (see texture_get_usages_supported_by_format()):
	// shader model 6.6 64-bit typed atomics run on an R32G32_UINT UAV.
	/* DATA_FORMAT_R64_UINT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_UINT },
	/* DATA_FORMAT_R64_SINT */ {},
	/* DATA_FORMAT_R64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64_UINT */ {},
	/* DATA_FORMAT_R64G64_SINT */ {},
	/* DATA_FORMAT_R64G64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64B64_UINT */ {},
	/* DATA_FORMAT_R64G64B64_SINT */ {},
	/* DATA_FORMAT_R64G64B64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64B64A64_UINT */ {},
	/* DATA_FORMAT_R64G64B64A64_SINT */ {},
	/* DATA_FORMAT_R64G64B64A64_SFLOAT */ {},
	/* DATA_FORMAT_B10G11R11_UFLOAT_PACK32 */ { DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT },
	/* DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32 */ { DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R9G9B9E5_SHAREDEXP },
	/* DATA_FORMAT_D16_UNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, 0, DXGI_FORMAT_D16_UNORM },
	/* DATA_FORMAT_X8_D24_UNORM_PACK32 */ { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_UNKNOWN, 0, DXGI_FORMAT_D24_UNORM_S8_UINT },
	/* DATA_FORMAT_D32_SFLOAT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, DXGI_FORMAT_D32_FLOAT },
	/* DATA_FORMAT_S8_UINT */ {},
	/* DATA_FORMAT_D16_UNORM_S8_UINT */ {},
	/* DATA_FORMAT_D24_UNORM_S8_UINT */ { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_UNKNOWN, 0, DXGI_FORMAT_D24_UNORM_S8_UINT },
	/* DATA_FORMAT_D32_SFLOAT_S8_UINT */ { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, DXGI_FORMAT_D32_FLOAT_S8X24_UINT },
	/* DATA_FORMAT_BC1_RGB_UNORM_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) },
	/* DATA_FORMAT_BC1_RGB_SRGB_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) },
	/* DATA_FORMAT_BC1_RGBA_UNORM_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM },
	/* DATA_FORMAT_BC1_RGBA_SRGB_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB },
	/* DATA_FORMAT_BC2_UNORM_BLOCK */ { DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM },
	/* DATA_FORMAT_BC2_SRGB_BLOCK */ { DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB },
	/* DATA_FORMAT_BC3_UNORM_BLOCK */ { DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM },
	/* DATA_FORMAT_BC3_SRGB_BLOCK */ { DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB },
	/* DATA_FORMAT_BC4_UNORM_BLOCK */ { DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM },
	/* DATA_FORMAT_BC4_SNORM_BLOCK */ { DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM },
	/* DATA_FORMAT_BC5_UNORM_BLOCK */ { DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM },
	/* DATA_FORMAT_BC5_SNORM_BLOCK */ { DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM },
	/* DATA_FORMAT_BC6H_UFLOAT_BLOCK */ { DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16 },
	/* DATA_FORMAT_BC6H_SFLOAT_BLOCK */ { DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16 },
	/* DATA_FORMAT_BC7_UNORM_BLOCK */ { DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM },
	/* DATA_FORMAT_BC7_SRGB_BLOCK */ { DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB },
	/* DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11_UNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11_SNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11G11_UNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11G11_SNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_4x4_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_4x4_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_SRGB_BLOCK */ {},
	/* DATA_FORMAT_G8B8G8R8_422_UNORM */ {},
	/* DATA_FORMAT_B8G8R8G8_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G8_B8R8_2PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8R8_2PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_444_UNORM */ {},
	/* DATA_FORMAT_R10X6_UNORM_PACK16 */ {},
	/* DATA_FORMAT_R10X6G10X6_UNORM_2PACK16 */ {},
	/* DATA_FORMAT_R10X6G10X6B10X6A10X6_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_R12X4_UNORM_PACK16 */ {},
	/* DATA_FORMAT_R12X4G12X4_UNORM_2PACK16 */ {},
	/* DATA_FORMAT_R12X4G12X4B12X4A12X4_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G16B16G16R16_422_UNORM */ {},
	/* DATA_FORMAT_B16G16R16G16_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G16_B16R16_2PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16R16_2PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_444_UNORM */ {},
	/* DATA_FORMAT_ASTC_4x4_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_SFLOAT_BLOCK*/ {},
	/* DATA_FORMAT_ASTC_10x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_SFLOAT_BLOCK */ {},
};

const DXGI_COLOR_SPACE_TYPE RenderingDeviceDriverD3D12::RD_TO_DXGI_COLOR_SPACE_TYPE[RDD::COLOR_SPACE_MAX]{
	/* COLOR_SPACE_REC709_LINEAR */ DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709,
	/* COLOR_SPACE_REC709_NONLINEAR_SRGB */ DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
};

static D3D12_CPU_DESCRIPTOR_HANDLE get_cpu_handle(D3D12_CPU_DESCRIPTOR_HANDLE p_handle, uint64_t p_index, uint32_t p_increment_size) {
	p_handle.ptr += p_index * p_increment_size;
	return p_handle;
}

static D3D12_GPU_DESCRIPTOR_HANDLE get_gpu_handle(D3D12_GPU_DESCRIPTOR_HANDLE p_handle, uint64_t p_index, uint32_t p_increment_size) {
	p_handle.ptr += p_index * p_increment_size;
	return p_handle;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::initialize(ID3D12Device *p_device, D3D12_DESCRIPTOR_HEAP_TYPE p_type, uint32_t p_num_descriptors, bool p_shader_visible) {
	D3D12MA::VIRTUAL_BLOCK_DESC block_desc = {};
	block_desc.Size = p_num_descriptors;

	HRESULT hr = D3D12MA::CreateVirtualBlock(&block_desc, virtual_block.GetAddressOf());
	ERR_FAIL_COND_V(FAILED(hr), ERR_CANT_CREATE);

	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	heap_desc.Type = p_type;
	heap_desc.NumDescriptors = p_num_descriptors;
	heap_desc.Flags = p_shader_visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

	hr = p_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(heap.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(FAILED(hr), ERR_CANT_CREATE, "CreateDescriptorHeap failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");

#if defined(_MSC_VER) || !defined(_WIN32)
	cpu_handle = heap->GetCPUDescriptorHandleForHeapStart();
	if (p_shader_visible) {
		gpu_handle = heap->GetGPUDescriptorHandleForHeapStart();
	}
#else
	heap->GetCPUDescriptorHandleForHeapStart(&cpu_handle);
	if (p_shader_visible) {
		heap->GetGPUDescriptorHandleForHeapStart(&gpu_handle);
	}
#endif

	increment_size = p_device->GetDescriptorHandleIncrementSize(p_type);

	return OK;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::allocate(uint32_t p_descriptor_count, Allocation &r_allocation) {
	D3D12MA::VIRTUAL_ALLOCATION_DESC desc = {};
	desc.Size = p_descriptor_count;

	D3D12MA::VirtualAllocation virtual_alloc = {};
	uint64_t offset = 0;
	HRESULT hr = virtual_block->Allocate(&desc, &virtual_alloc, &offset);

	// This error is expected, and needs to be handled by the caller.
	if (hr == E_OUTOFMEMORY) {
		return ERR_OUT_OF_MEMORY;
	}

	ERR_FAIL_COND_V_MSG(FAILED(hr), ERR_CANT_CREATE, "Allocate failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");

	r_allocation.virtual_alloc_handle = virtual_alloc.AllocHandle;
	r_allocation.offset = offset;
	r_allocation.cpu_handle = get_cpu_handle(cpu_handle, offset, increment_size);
	r_allocation.gpu_handle = get_gpu_handle(gpu_handle, offset, increment_size);

	return OK;
}

void RenderingDeviceDriverD3D12::DescriptorHeap::free(const Allocation &p_allocation) {
	D3D12MA::VirtualAllocation virtual_alloc = {};
	virtual_alloc.AllocHandle = p_allocation.virtual_alloc_handle;

	virtual_block->FreeAllocation(virtual_alloc);
}

// GodotNext: rd_bindless (#176)

Error RenderingDeviceDriverD3D12::BindlessReservation::initialize(DescriptorHeap &p_heap, uint32_t p_descriptor_count, uint32_t p_range_size) {
	DEV_ASSERT(p_descriptor_count % p_range_size == 0);
	Error err = p_heap.allocate(p_descriptor_count, allocation);
	ERR_FAIL_COND_V(err != OK, err);
	range_size = p_range_size;
	ranges_used.resize(p_descriptor_count / p_range_size);
	for (bool &used : ranges_used) {
		used = false;
	}
	return OK;
}

void RenderingDeviceDriverD3D12::BindlessReservation::finalize(DescriptorHeap &p_heap) {
	if (allocation.virtual_alloc_handle != 0) {
		p_heap.free(allocation);
		allocation = DescriptorHeap::Allocation();
	}
	ranges_used.clear();
}

bool RenderingDeviceDriverD3D12::BindlessReservation::take(const DescriptorHeap &p_heap, DescriptorHeap::Allocation &r_allocation) {
	for (uint32_t i = 0; i < ranges_used.size(); i++) {
		if (ranges_used[i]) {
			continue;
		}
		ranges_used[i] = true;
		// The range belongs to the reservation's allocation, so it has no allocation handle of its own.
		r_allocation.virtual_alloc_handle = 0;
		r_allocation.offset = allocation.offset + uint64_t(i) * range_size;
		r_allocation.cpu_handle = get_cpu_handle(p_heap.cpu_handle, r_allocation.offset, p_heap.increment_size);
		r_allocation.gpu_handle = get_gpu_handle(p_heap.gpu_handle, r_allocation.offset, p_heap.increment_size);
		return true;
	}
	return false;
}

void RenderingDeviceDriverD3D12::BindlessReservation::give_back(const DescriptorHeap::Allocation &p_allocation) {
	ERR_FAIL_COND(p_allocation.offset < allocation.offset);
	const uint64_t index = (p_allocation.offset - allocation.offset) / range_size;
	ERR_FAIL_UNSIGNED_INDEX(index, uint64_t(ranges_used.size()));
	ranges_used[index] = false;
}

void RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::initialize(ID3D12Device *p_device, D3D12_DESCRIPTOR_HEAP_TYPE p_type) {
	type = p_type;
	increment_size = p_device->GetDescriptorHandleIncrementSize(p_type);
}

Error RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::allocate(uint32_t p_descriptor_count, ID3D12Device *p_device, Allocation &r_allocation) {
	MutexLock lock(mutex);

	bool allocated = false;
	for (uint32_t i = 0; i < heaps.size(); i++) {
		Error err = heaps[i].allocate(p_descriptor_count, r_allocation);

		if (err == OK) {
			r_allocation.heap_index = i;
			allocated = true;
			break;
		}

		// Only "out of memory" error is expected.
		ERR_FAIL_COND_V(err != ERR_OUT_OF_MEMORY, err);
	}

	// Create new block.
	if (!allocated) {
		uint32_t heap_index = heaps.size();

		DescriptorHeap heap;
		Error err = heap.initialize(p_device, type, MAX(2048u, p_descriptor_count), false);
		ERR_FAIL_COND_V(err != OK, err);

		heaps.push_back(std::move(heap));

		err = heaps[heap_index].allocate(p_descriptor_count, r_allocation);
		ERR_FAIL_COND_V(err != OK, err);

		r_allocation.heap_index = heap_index;
	}

	return OK;
}

void RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::free(const Allocation &p_allocation) {
	if (p_allocation.heap_index != UINT_MAX) {
		MutexLock lock(mutex);
		heaps[p_allocation.heap_index].free(p_allocation);
	}
}

static const D3D12_COMPARISON_FUNC RD_TO_D3D12_COMPARE_OP[RDD::COMPARE_OP_MAX] = {
	D3D12_COMPARISON_FUNC_NEVER,
	D3D12_COMPARISON_FUNC_LESS,
	D3D12_COMPARISON_FUNC_EQUAL,
	D3D12_COMPARISON_FUNC_LESS_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER,
	D3D12_COMPARISON_FUNC_NOT_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER_EQUAL,
	D3D12_COMPARISON_FUNC_ALWAYS,
};

uint32_t RenderingDeviceDriverD3D12::SubgroupCapabilities::supported_stages_flags_rd() const {
	// If there's a way to check exactly which are supported, I have yet to find it.
	return (
			RenderingDeviceCommons::ShaderStage::SHADER_STAGE_FRAGMENT_BIT |
			RenderingDeviceCommons::ShaderStage::SHADER_STAGE_COMPUTE_BIT);
}

uint32_t RenderingDeviceDriverD3D12::SubgroupCapabilities::supported_operations_flags_rd() const {
	if (!wave_ops_supported) {
		return 0;
	} else {
		return (
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_BASIC_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_BALLOT_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_VOTE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_SHUFFLE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_SHUFFLE_RELATIVE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_QUAD_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_ARITHMETIC_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_CLUSTERED_BIT);
	}
}

static bool _d3d12_is_muted_debug_message(D3D12_MESSAGE_SEVERITY p_severity, D3D12_MESSAGE_ID p_id) {
	if (p_severity == D3D12_MESSAGE_SEVERITY_INFO) {
		return true;
	}
	switch (p_id) {
		case D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE:
		case D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE:
		// These happen due to how D3D12MA manages buffers; seems benign.
		case D3D12_MESSAGE_ID_HEAP_ADDRESS_RANGE_HAS_NO_RESOURCE:
		case D3D12_MESSAGE_ID_HEAP_ADDRESS_RANGE_INTERSECTS_MULTIPLE_BUFFERS:
		// Seemingly a false positive.
		case D3D12_MESSAGE_ID_DATA_STATIC_WHILE_SET_AT_EXECUTE_DESCRIPTOR_INVALID_DATA_CHANGE:
		// Agility SDK 1.714+ optimization hint (D3D12_MESSAGE_ID_NON_OPTIMAL_BARRIER_ONLY_EXECUTE_COMMAND_LISTS)
		// emitted on Godot's startup/shutdown barrier-only setup command lists.
		case static_cast<D3D12_MESSAGE_ID>(1356):
			return true;
		default:
			return false;
	}
}

void RenderingDeviceDriverD3D12::_debug_message_func(D3D12_MESSAGE_CATEGORY p_category, D3D12_MESSAGE_SEVERITY p_severity, D3D12_MESSAGE_ID p_id, LPCSTR p_description, void *p_context) {
	if (_d3d12_is_muted_debug_message(p_severity, p_id)) {
		return;
	}
	String type_string;
	switch (p_category) {
		case D3D12_MESSAGE_CATEGORY_APPLICATION_DEFINED:
			type_string = "APPLICATION_DEFINED";
			break;
		case D3D12_MESSAGE_CATEGORY_MISCELLANEOUS:
			type_string = "MISCELLANEOUS";
			break;
		case D3D12_MESSAGE_CATEGORY_INITIALIZATION:
			type_string = "INITIALIZATION";
			break;
		case D3D12_MESSAGE_CATEGORY_CLEANUP:
			type_string = "CLEANUP";
			break;
		case D3D12_MESSAGE_CATEGORY_COMPILATION:
			type_string = "COMPILATION";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_CREATION:
			type_string = "STATE_CREATION";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_SETTING:
			type_string = "STATE_SETTING";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_GETTING:
			type_string = "STATE_GETTING";
			break;
		case D3D12_MESSAGE_CATEGORY_RESOURCE_MANIPULATION:
			type_string = "RESOURCE_MANIPULATION";
			break;
		case D3D12_MESSAGE_CATEGORY_EXECUTION:
			type_string = "EXECUTION";
			break;
		case D3D12_MESSAGE_CATEGORY_SHADER:
			type_string = "SHADER";
			break;
	}

	String error_message(type_string +
			" - Message Id Number: " + String::num_int64(p_id) +
			"\n\t" + p_description);

	// Convert D3D12 severity to our own log macros.
	switch (p_severity) {
		case D3D12_MESSAGE_SEVERITY_MESSAGE:
			print_verbose(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_INFO:
			print_line(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_WARNING:
			WARN_PRINT(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_ERROR:
		case D3D12_MESSAGE_SEVERITY_CORRUPTION:
			ERR_PRINT(error_message);
			CRASH_COND_MSG(Engine::get_singleton()->is_abort_on_gpu_errors_enabled(),
					"Crashing, because abort on GPU errors is enabled.");
			break;
	}
}

/******************/
/**** RESOURCE ****/
/******************/

static const D3D12_RESOURCE_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_RESOURCE_DIMENSION[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_RESOURCE_DIMENSION_TEXTURE1D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE3D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE1D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
};

void RenderingDeviceDriverD3D12::_resource_transition_batch(CommandBufferInfo *p_command_buffer, ResourceInfo *p_resource, uint32_t p_subresource, uint32_t p_num_planes, D3D12_RESOURCE_STATES p_new_state) {
	DEV_ASSERT(p_subresource != UINT32_MAX); // We don't support an "all-resources" command here.

	ResourceInfo::States *res_states = p_resource->states_ptr;
	D3D12_RESOURCE_STATES *curr_state = &res_states->subresource_states[p_subresource];

	// Transitions can be considered redundant if the current state has all the bits of the new state.
	// This check does not apply to the common state however, which must resort to checking if the state is the same (0).
	bool any_state_is_common = *curr_state == D3D12_RESOURCE_STATE_COMMON || p_new_state == D3D12_RESOURCE_STATE_COMMON;
	bool redundant_transition = any_state_is_common ? *curr_state == p_new_state : ((*curr_state) & p_new_state) == p_new_state;
	if (redundant_transition) {
		bool just_written = *curr_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;
		if (needs_uav_barrier) {
			if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + 1) {
				p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + 1);
			}
			p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(p_resource->resource);
			p_command_buffer->res_barriers_count++;
			res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
		}
	} else {
		uint64_t subres_mask_piece = ((uint64_t)1 << (p_subresource & 0b111111));
		uint8_t subres_qword = p_subresource >> 6;

		if (p_command_buffer->res_barriers_requests.has(res_states)) {
			BarrierRequest &br = p_command_buffer->res_barriers_requests.get(res_states);
			DEV_ASSERT(br.dx_resource == p_resource->resource);
			DEV_ASSERT(br.subres_mask_qwords == STEPIFY(res_states->subresource_states.size(), 64) / 64);
			DEV_ASSERT(br.planes == p_num_planes);

			// First, find if the subresource already has a barrier scheduled.
			uint8_t curr_group_idx = 0;
			bool same_transition_scheduled = false;
			for (curr_group_idx = 0; curr_group_idx < br.groups_count; curr_group_idx++) {
				if (unlikely(br.groups[curr_group_idx].states == BarrierRequest::DELETED_GROUP)) {
					continue;
				}
				if ((br.groups[curr_group_idx].subres_mask[subres_qword] & subres_mask_piece)) {
					uint32_t state_mask = br.groups[curr_group_idx].states;
					same_transition_scheduled = (state_mask & (uint32_t)p_new_state) == (uint32_t)p_new_state;
					break;
				}
			}
			if (!same_transition_scheduled) {
				bool subres_already_there = curr_group_idx != br.groups_count;
				D3D12_RESOURCE_STATES final_states = {};
				if (subres_already_there) {
					final_states = br.groups[curr_group_idx].states;
					final_states |= p_new_state;
					// D3D12 legacy states disallow combining any write state with another state bit.
					// If a resource transitions between incompatible states within one unflushed batch,
					// flush the earlier transitions first and start a clean batch for this state.
					constexpr uint32_t WRITE_STATES = D3D12_RESOURCE_STATE_RENDER_TARGET |
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
							D3D12_RESOURCE_STATE_DEPTH_WRITE |
							D3D12_RESOURCE_STATE_STREAM_OUT |
							D3D12_RESOURCE_STATE_COPY_DEST |
							D3D12_RESOURCE_STATE_RESOLVE_DEST |
							D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
					const uint32_t combined = static_cast<uint32_t>(final_states);
					if ((combined & WRITE_STATES) != 0u && (combined & (combined - 1u)) != 0u) {
						_resource_transitions_flush(p_command_buffer);
						_resource_transition_batch(p_command_buffer, p_resource, p_subresource, p_num_planes, p_new_state);
						return;
					}
					bool subres_alone = true;
					for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
						if (i == subres_qword) {
							if (br.groups[curr_group_idx].subres_mask[i] != subres_mask_piece) {
								subres_alone = false;
								break;
							}
						} else {
							if (br.groups[curr_group_idx].subres_mask[i] != 0) {
								subres_alone = false;
								break;
							}
						}
					}
					bool relocated = false;
					if (subres_alone) {
						// Subresource is there by itself.
						for (uint8_t i = 0; i < br.groups_count; i++) {
							if (unlikely(i == curr_group_idx)) {
								continue;
							}
							if (unlikely(br.groups[i].states == BarrierRequest::DELETED_GROUP)) {
								continue;
							}
							// There's another group with the final states; relocate to it.
							if (br.groups[i].states == final_states) {
								br.groups[curr_group_idx].subres_mask[subres_qword] &= ~subres_mask_piece;
								relocated = true;
								break;
							}
						}
						if (relocated) {
							// Let's delete the group where it used to be by itself.
							if (curr_group_idx == br.groups_count - 1) {
								br.groups_count--;
							} else {
								br.groups[curr_group_idx].states = BarrierRequest::DELETED_GROUP;
							}
						} else {
							// Its current group, where it's alone, can extend its states.
							br.groups[curr_group_idx].states = final_states;
						}
					} else {
						// Already there, but not by itself and the state mask is different, so it now belongs to a different group.
						br.groups[curr_group_idx].subres_mask[subres_qword] &= ~subres_mask_piece;
						subres_already_there = false;
					}
				} else {
					final_states = p_new_state;
				}
				if (!subres_already_there) {
					// See if it fits exactly the states of some of the groups to fit it there.
					for (uint8_t i = 0; i < br.groups_count; i++) {
						if (unlikely(i == curr_group_idx)) {
							continue;
						}
						if (unlikely(br.groups[i].states == BarrierRequest::DELETED_GROUP)) {
							continue;
						}
						if (br.groups[i].states == final_states) {
							br.groups[i].subres_mask[subres_qword] |= subres_mask_piece;
							subres_already_there = true;
							break;
						}
					}
					if (!subres_already_there) {
						// Add a new group to accommodate this subresource.
						uint8_t group_to_fill = 0;
						if (br.groups_count < BarrierRequest::MAX_GROUPS) {
							// There are still free groups.
							group_to_fill = br.groups_count;
							br.groups_count++;
						} else {
							// Let's try to take over a deleted one.
							for (; group_to_fill < br.groups_count; group_to_fill++) {
								if (unlikely(br.groups[group_to_fill].states == BarrierRequest::DELETED_GROUP)) {
									break;
								}
							}
							CRASH_COND(group_to_fill == br.groups_count);
						}

						br.groups[group_to_fill].states = final_states;
						for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
							if (unlikely(i == subres_qword)) {
								br.groups[group_to_fill].subres_mask[i] = subres_mask_piece;
							} else {
								br.groups[group_to_fill].subres_mask[i] = 0;
							}
						}
					}
				}
			}
		} else {
			BarrierRequest &br = p_command_buffer->res_barriers_requests[res_states];
			br.dx_resource = p_resource->resource;
			br.subres_mask_qwords = STEPIFY(p_resource->states_ptr->subresource_states.size(), 64) / 64;
			CRASH_COND(p_resource->states_ptr->subresource_states.size() > BarrierRequest::MAX_SUBRESOURCES);
			br.planes = p_num_planes;
			br.groups[0].states = p_new_state;
			for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
				if (unlikely(i == subres_qword)) {
					br.groups[0].subres_mask[i] = subres_mask_piece;
				} else {
					br.groups[0].subres_mask[i] = 0;
				}
			}
			br.groups_count = 1;
		}
	}
}

void RenderingDeviceDriverD3D12::_resource_transitions_flush(CommandBufferInfo *p_command_buffer) {
	for (const KeyValue<ResourceInfo::States *, BarrierRequest> &E : p_command_buffer->res_barriers_requests) {
		ResourceInfo::States *res_states = E.key;
		const BarrierRequest &br = E.value;

		uint32_t num_subresources = res_states->subresource_states.size();

		// When there's not a lot of subresources, the empirical finding is that it's better
		// to avoid attempting the single-barrier optimization.
		static const uint32_t SINGLE_BARRIER_ATTEMPT_MAX_NUM_SUBRESOURCES = 48;

		bool may_do_single_barrier = br.groups_count == 1 && num_subresources * br.planes >= SINGLE_BARRIER_ATTEMPT_MAX_NUM_SUBRESOURCES;
		if (may_do_single_barrier) {
			// A single group means we may be able to do a single all-subresources barrier.

			{
				// First requisite is that all subresources are involved.

				uint8_t subres_mask_full_qwords = num_subresources / 64;
				for (uint32_t i = 0; i < subres_mask_full_qwords; i++) {
					if (br.groups[0].subres_mask[i] != UINT64_MAX) {
						may_do_single_barrier = false;
						break;
					}
				}
				if (may_do_single_barrier) {
					if (num_subresources % 64) {
						DEV_ASSERT(br.subres_mask_qwords == subres_mask_full_qwords + 1);
						uint64_t mask_tail_qword = 0;
						for (uint8_t i = 0; i < num_subresources % 64; i++) {
							mask_tail_qword |= ((uint64_t)1 << i);
						}
						if ((br.groups[0].subres_mask[subres_mask_full_qwords] & mask_tail_qword) != mask_tail_qword) {
							may_do_single_barrier = false;
						}
					}
				}
			}

			if (may_do_single_barrier) {
				// Second requisite is that the source state is the same for all.

				for (uint32_t i = 1; i < num_subresources; i++) {
					if (res_states->subresource_states[i] != res_states->subresource_states[0]) {
						may_do_single_barrier = false;
						break;
					}
				}

				if (may_do_single_barrier) {
					// Hurray!, we can do a single barrier (plus maybe a UAV one, too).

					bool just_written = res_states->subresource_states[0] == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;

					uint32_t needed_barriers = (needs_uav_barrier ? 1 : 0) + 1;
					if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + needed_barriers) {
						p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + needed_barriers);
					}

					if (needs_uav_barrier) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(br.dx_resource);
						p_command_buffer->res_barriers_count++;
						res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
					}

					if (res_states->subresource_states[0] != br.groups[0].states) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::Transition(br.dx_resource, res_states->subresource_states[0], br.groups[0].states, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
						p_command_buffer->res_barriers_count++;
					}

					for (uint32_t i = 0; i < num_subresources; i++) {
						res_states->subresource_states[i] = br.groups[0].states;
					}
				}
			}
		}

		if (!may_do_single_barrier) {
			for (uint8_t i = 0; i < br.groups_count; i++) {
				const BarrierRequest::Group &g = E.value.groups[i];

				if (unlikely(g.states == BarrierRequest::DELETED_GROUP)) {
					continue;
				}

				uint32_t subresource = 0;
				do {
					uint64_t subres_mask_piece = ((uint64_t)1 << (subresource % 64));
					uint8_t subres_qword = subresource / 64;

					if (likely(g.subres_mask[subres_qword] == 0)) {
						subresource += 64;
						continue;
					}

					if (likely(!(g.subres_mask[subres_qword] & subres_mask_piece))) {
						subresource++;
						continue;
					}

					D3D12_RESOURCE_STATES *curr_state = &res_states->subresource_states[subresource];

					bool just_written = *curr_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;

					uint32_t needed_barriers = (needs_uav_barrier ? 1 : 0) + br.planes;
					if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + needed_barriers) {
						p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + needed_barriers);
					}

					if (needs_uav_barrier) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(br.dx_resource);
						p_command_buffer->res_barriers_count++;
						res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
					}

					if (*curr_state != g.states) {
						for (uint8_t k = 0; k < br.planes; k++) {
							p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::Transition(br.dx_resource, *curr_state, g.states, subresource + k * num_subresources);
							p_command_buffer->res_barriers_count++;
						}
					}

					*curr_state = g.states;

					subresource++;
				} while (subresource < num_subresources);
			}
		}
	}

	if (p_command_buffer->res_barriers_count) {
		p_command_buffer->cmd_list->ResourceBarrier(p_command_buffer->res_barriers_count, p_command_buffer->res_barriers.ptr());
		p_command_buffer->res_barriers_requests.clear();
	}

	p_command_buffer->res_barriers_count = 0;
	p_command_buffer->res_barriers_batch++;
}

/*****************/
/**** BUFFERS ****/
/*****************/

RDD::BufferID RenderingDeviceDriverD3D12::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	uint32_t alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT; // 16 bytes is reasonable.
	if (p_usage.has_flag(BUFFER_USAGE_UNIFORM_BIT)) {
		// 256 bytes is absurd. Only use it when required.
		alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	}

	// We don't have VMA like in Vulkan, that takes care of the details. We must align the size.
	p_size = STEPIFY(p_size, alignment);

	const size_t original_size = p_size;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		p_size = p_size * frames.size();
	}

	bool buffer_device_address = p_usage.has_flag(RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT);
	ERR_FAIL_COND_V_MSG(buffer_device_address && !shader_capabilities.buffer_device_address_supported(), RDD::BufferID(), "Buffer device address is unsupported on this device.");

	// GodotNext: d3d12_dxr (#118). Acceleration-structure storage needs unordered access.
	const bool acceleration_structure = p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT);
	ERR_FAIL_COND_V_MSG(acceleration_structure && p_allocation_type != MEMORY_ALLOCATION_TYPE_GPU, RDD::BufferID(), "Acceleration-structure storage must be GPU memory.");

	CD3DX12_RESOURCE_DESC1 resource_desc = CD3DX12_RESOURCE_DESC1::Buffer(p_size);
	if (p_usage.has_flag(RDD::BUFFER_USAGE_STORAGE_BIT) || buffer_device_address || acceleration_structure) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	} else {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
	}

	D3D12MA::ALLOCATION_DESC allocation_desc = {};
	allocation_desc.HeapType = D3D12_HEAP_TYPE_DEFAULT;
	// GodotNext: d3d12_rt_pipelines (#121). A shader table starts on a 64-byte boundary
	// (D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT). Tight alignment may place a buffer on an 8-byte one, but a committed
	// buffer is always 4 KiB aligned.
	if (p_usage.has_flag(BUFFER_USAGE_SHADER_BINDING_TABLE_BIT)) {
		allocation_desc.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED;
	}
	D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
	switch (p_allocation_type) {
		case MEMORY_ALLOCATION_TYPE_CPU: {
			bool is_src = p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT);
			bool is_dst = p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT);
			if (is_src && !is_dst) {
				// Looks like a staging buffer: CPU maps, writes sequentially, then GPU copies to VRAM.
				if (buffer_device_address) {
					// Use the custom UPLOAD pool to bypass the runtime validation that prevents ALLOW_UNORDERED_ACCESS from being used.
					allocation_desc.CustomPool = custom_upload_pool.Get();
				} else {
					allocation_desc.HeapType = D3D12_HEAP_TYPE_UPLOAD;
				}
				initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
			}
			if (is_dst && !is_src) {
				// Looks like a readback buffer: GPU copies from VRAM, then CPU maps and reads.
				if (buffer_device_address) {
					// Use the custom READBACK pool to bypass the runtime validation that prevents ALLOW_UNORDERED_ACCESS from being used.
					allocation_desc.CustomPool = custom_readback_pool.Get();
				} else {
					allocation_desc.HeapType = D3D12_HEAP_TYPE_READBACK;
				}
				initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
			}
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU: {
			// Use default parameters.
			if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
				allocation_desc.HeapType = dynamic_persistent_upload_heap;

				// D3D12_HEAP_TYPE_UPLOAD mandates D3D12_RESOURCE_STATE_GENERIC_READ.
				if (dynamic_persistent_upload_heap == D3D12_HEAP_TYPE_UPLOAD) {
					initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
				}

				// We can't use STORAGE for write access, just for read.
				resource_desc.Flags = resource_desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			}
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE: {
			if (misc_features_support.gpu_upload_heap_supported) {
				allocation_desc.HeapType = D3D12_HEAP_TYPE_GPU_UPLOAD;
			} else if (misc_features_support.uma_supported) {
				allocation_desc.CustomPool = custom_upload_pool.Get();
			} else {
				ERR_FAIL_V_MSG(BufferID(), "GPU mappable buffers are unsupported on this device.");
			}
		} break;
	}

	// GodotNext: d3d12_dxr (#118). An acceleration structure's buffer is created in, and never leaves,
	// D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE. With enhanced barriers buffers have no
	// state, so the resource flag marks it instead.
	if (acceleration_structure) {
		initial_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
		if (barrier_capabilities.enhanced_barriers_supported) {
			resource_desc.Flags |= D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;
		}
	}

	ComPtr<ID3D12Resource> buffer;
	ComPtr<D3D12MA::Allocation> allocation;
	HRESULT res;
	if (barrier_capabilities.enhanced_barriers_supported) {
		res = allocator->CreateResource3(
				&allocation_desc,
				&resource_desc,
				D3D12_BARRIER_LAYOUT_UNDEFINED,
				nullptr,
				0,
				nullptr,
				allocation.GetAddressOf(),
				IID_PPV_ARGS(buffer.GetAddressOf()));
	} else {
		res = allocator->CreateResource(
				&allocation_desc,
				reinterpret_cast<const D3D12_RESOURCE_DESC *>(&resource_desc),
				initial_state,
				nullptr,
				allocation.GetAddressOf(),
				IID_PPV_ARGS(buffer.GetAddressOf()));
	}

	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), BufferID(), "Can't create buffer of size: " + itos(p_size) + ", error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// If device address usage is requested, create a UAV descriptor expected by spirv2dxil.
	DescriptorHeap::Allocation device_address_uav_alloc = {};
	if (buffer_device_address) {
		Error err;
		{
			MutexLock lock(resource_descriptor_heap_mutex);

			err = resource_descriptor_heap.allocate(1, device_address_uav_alloc);
		}

		if (unlikely(err != OK)) {
			ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, BufferID(), "Cannot create buffer because there's not enough room in the RESOURCES descriptor heap.\n"
																	  "Please increase the value of the rendering/rendering_device/d3d12/max_resource_descriptors project setting.");

			ERR_FAIL_V_MSG(BufferID(), "Failed to allocate buffer descriptor.");
		}

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
		uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		uav_desc.Buffer.NumElements = p_size / 4;
		device->CreateUnorderedAccessView(buffer.Get(), nullptr, &uav_desc, device_address_uav_alloc.cpu_handle);
	}

	// Bookkeep.

	BufferInfo *buf_info;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		void *persistent_ptr = nullptr;
		res = buffer->Map(0, &VOID_RANGE, &persistent_ptr);
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), BufferID(), "Map failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

		BufferDynamicInfo *dyn_buffer = VersatileResource::allocate<BufferDynamicInfo>(resources_allocator);
		buf_info = dyn_buffer;
#ifdef DEBUG_ENABLED
		dyn_buffer->last_frame_mapped = p_frames_drawn - 1ul;
#endif
		dyn_buffer->frame_idx = 0u;
		dyn_buffer->persistent_ptr = (uint8_t *)persistent_ptr;
	} else {
		buf_info = VersatileResource::allocate<BufferInfo>(resources_allocator);
	}
	buf_info->resource = buffer.Get();
	buf_info->owner_info.resource = buffer;
	buf_info->owner_info.allocation = allocation;
	buf_info->owner_info.states.subresource_states.push_back(initial_state);
	buf_info->states_ptr = &buf_info->owner_info.states;
	buf_info->gpu_virtual_address = buffer->GetGPUVirtualAddress();
	buf_info->size = original_size;
	buf_info->device_address_uav_alloc = device_address_uav_alloc;
	buf_info->flags.is_dynamic = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);

	return BufferID(buf_info);
}

bool RenderingDeviceDriverD3D12::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	buf_info->texel_format = p_format;
	return true;
}

void RenderingDeviceDriverD3D12::buffer_free(BufferID p_buffer) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;

	if (buf_info->device_address_uav_alloc.virtual_alloc_handle != 0) {
		MutexLock lock(resource_descriptor_heap_mutex);

		resource_descriptor_heap.free(buf_info->device_address_uav_alloc);
	}

	if (buf_info->is_dynamic()) {
		buf_info->resource->Unmap(0, &VOID_RANGE);
		VersatileResource::free(resources_allocator, (BufferDynamicInfo *)buf_info);
	} else {
		VersatileResource::free(resources_allocator, buf_info);
	}
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_allocation_size(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	return buf_info->owner_info.allocation ? buf_info->owner_info.allocation->GetSize() : 0;
}

uint8_t *RenderingDeviceDriverD3D12::buffer_map(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	void *data_ptr = nullptr;
	HRESULT res = buf_info->resource->Map(0, &VOID_RANGE, &data_ptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), nullptr, "Map failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return (uint8_t *)data_ptr;
}

void RenderingDeviceDriverD3D12::buffer_unmap(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	buf_info->resource->Unmap(0, &VOID_RANGE);
}

uint8_t *RenderingDeviceDriverD3D12::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	BufferDynamicInfo *buf_info = (BufferDynamicInfo *)p_buffer.id;
	ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), nullptr, "Buffer must have BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT. Use buffer_map() instead.");
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V_MSG(buf_info->last_frame_mapped == p_frames_drawn, nullptr, "Buffers with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT must only be mapped once per frame. Otherwise there could be race conditions with the GPU. Amalgamate all data uploading into one map(), use an extra buffer or remove the bit.");
	buf_info->last_frame_mapped = p_frames_drawn;
#endif
	buf_info->frame_idx = (buf_info->frame_idx + 1u) % frames.size();
	return buf_info->persistent_ptr + buf_info->frame_idx * buf_info->size;
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	uint64_t mask = 0u;
	uint64_t shift = 0u;

	for (const BufferID &buf : p_buffers) {
		const BufferInfo *buf_info = (const BufferInfo *)buf.id;
		if (!buf_info->is_dynamic()) {
			continue;
		}
		const BufferDynamicInfo *dyn_buf = (const BufferDynamicInfo *)buf.id;
		mask |= dyn_buf->frame_idx << shift;
		// We can encode the frame index in 2 bits since frame_count won't be > 4.
		shift += 2UL;
	}

	return mask;
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_device_address(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	DEV_ASSERT(buf_info->device_address_uav_alloc.virtual_alloc_handle);
	// This is the format expected by spirv2dxil. The descriptor is loaded via ResourceDescriptorHeap using the index in the high 32 bits of the device address.
	return (buf_info->device_address_uav_alloc.offset << 32ull) | (0xD3ull << 56);
}

/*****************/
/**** TEXTURE ****/
/*****************/

static const D3D12_SRV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_SRV_DIMENSION_TEXTURE1D,
	D3D12_SRV_DIMENSION_TEXTURE2D,
	D3D12_SRV_DIMENSION_TEXTURE3D,
	D3D12_SRV_DIMENSION_TEXTURECUBE,
	D3D12_SRV_DIMENSION_TEXTURE1DARRAY,
	D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
	D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
};

static const D3D12_SRV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_TEXTURE2DMS,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY,
	D3D12_SRV_DIMENSION_UNKNOWN,
};

static const D3D12_UAV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_UAV_DIMENSION_TEXTURE1D,
	D3D12_UAV_DIMENSION_TEXTURE2D,
	D3D12_UAV_DIMENSION_TEXTURE3D,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE1DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
};

uint32_t RenderingDeviceDriverD3D12::_find_max_common_supported_sample_count(VectorView<DXGI_FORMAT> p_formats) {
	uint32_t common = UINT32_MAX;

	MutexLock lock(format_sample_counts_mask_cache_mutex);
	for (uint32_t i = 0; i < p_formats.size(); i++) {
		if (format_sample_counts_mask_cache.has(p_formats[i])) {
			common &= format_sample_counts_mask_cache[p_formats[i]];
		} else {
			D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msql = {};
			msql.Format = p_formats[i];
			uint32_t mask = 0;
			for (int samples = 1 << (TEXTURE_SAMPLES_MAX - 1); samples >= 1; samples /= 2) {
				msql.SampleCount = (UINT)samples;
				HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msql, sizeof(msql));
				if (SUCCEEDED(res) && msql.NumQualityLevels) {
					int bit = Math::get_shift_from_power_of_2((uint32_t)samples);
					ERR_FAIL_COND_V(bit == -1, 1);
					mask |= (uint32_t)(1 << bit);
				}
			}
			format_sample_counts_mask_cache.insert(p_formats[i], mask);
			common &= mask;
		}
	}
	if (common == UINT32_MAX) {
		return 1;
	} else {
		return ((uint32_t)1 << Math::nearest_shift(common));
	}
}

UINT RenderingDeviceDriverD3D12::_compute_component_mapping(const RDD::TextureView &p_view) {
	UINT base_swizzle = RD_TO_D3D12_FORMAT[p_view.format].swizzle;

	D3D12_SHADER_COMPONENT_MAPPING component_swizzles[TEXTURE_SWIZZLE_MAX] = {
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, // Unused.
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
		// These will be D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_*.
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(0, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(1, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(2, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(3, base_swizzle),
	};

	return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
			p_view.swizzle_r == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_R] : component_swizzles[p_view.swizzle_r],
			p_view.swizzle_g == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_G] : component_swizzles[p_view.swizzle_g],
			p_view.swizzle_b == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_B] : component_swizzles[p_view.swizzle_b],
			p_view.swizzle_a == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_A] : component_swizzles[p_view.swizzle_a]);
}

UINT RenderingDeviceDriverD3D12::_compute_plane_slice(DataFormat p_format, BitField<TextureAspectBits> p_aspect_bits) {
	TextureAspect aspect = TEXTURE_ASPECT_MAX;

	if (p_aspect_bits.has_flag(TEXTURE_ASPECT_COLOR_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_COLOR;
	}
	if (p_aspect_bits.has_flag(TEXTURE_ASPECT_DEPTH_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_DEPTH;
	} else if (p_aspect_bits.has_flag(TEXTURE_ASPECT_STENCIL_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_STENCIL;
	}

	DEV_ASSERT(aspect != TEXTURE_ASPECT_MAX);

	return _compute_plane_slice(p_format, aspect);
}

UINT RenderingDeviceDriverD3D12::_compute_plane_slice(DataFormat p_format, TextureAspect p_aspect) {
	switch (p_aspect) {
		case TEXTURE_ASPECT_COLOR:
			// The plane must be 0 for the color aspect (assuming the format is a regular color one, which must be the case).
			return 0;
		case TEXTURE_ASPECT_DEPTH:
			// The plane must be 0 for the color or depth aspect
			return 0;
		case TEXTURE_ASPECT_STENCIL:
			// The plane may be 0 for the stencil aspect (if the format is stencil-only), or 1 (if the format is depth-stencil; other cases are ill).
			return format_get_plane_count(p_format) == 2 ? 1 : 0;
		default:
			DEV_ASSERT(false);
			return 0;
	}
}

UINT RenderingDeviceDriverD3D12::_compute_subresource_from_layers(TextureInfo *p_texture, const TextureSubresourceLayers &p_layers, uint32_t p_layer_offset) {
	return D3D12CalcSubresource(p_layers.mipmap, p_layers.base_layer + p_layer_offset, _compute_plane_slice(p_texture->format, p_layers.aspect), p_texture->desc.MipLevels, p_texture->desc.ArraySize());
}

void RenderingDeviceDriverD3D12::_discard_texture_subresources(const TextureInfo *p_tex_info, const CommandBufferInfo *p_cmd_buf_info) {
	uint32_t planes = 1;
	if ((p_tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		planes = format_get_plane_count(p_tex_info->format);
	}
	D3D12_DISCARD_REGION dr = {};
	dr.NumRects = p_cmd_buf_info->render_pass_state.region_is_all ? 0 : 1;
	dr.pRects = p_cmd_buf_info->render_pass_state.region_is_all ? nullptr : &p_cmd_buf_info->render_pass_state.region_rect;
	dr.FirstSubresource = UINT_MAX;
	dr.NumSubresources = 0;
	for (uint32_t u = 0; u < planes; u++) {
		for (uint32_t v = 0; v < p_tex_info->layers; v++) {
			for (uint32_t w = 0; w < p_tex_info->mipmaps; w++) {
				UINT subresource = D3D12CalcSubresource(
						p_tex_info->base_mip + w,
						p_tex_info->base_layer + v,
						u,
						p_tex_info->desc.MipLevels,
						p_tex_info->desc.ArraySize());
				if (dr.NumSubresources == 0) {
					dr.FirstSubresource = subresource;
					dr.NumSubresources = 1;
				} else if (dr.FirstSubresource + dr.NumSubresources == subresource) {
					dr.NumSubresources++;
				} else {
					p_cmd_buf_info->cmd_list->DiscardResource(p_tex_info->resource, &dr);
					dr.FirstSubresource = subresource;
					dr.NumSubresources = 1;
				}
			}
		}
	}
	if (dr.NumSubresources) {
		p_cmd_buf_info->cmd_list->DiscardResource(p_tex_info->resource, &dr);
	}
}

bool RenderingDeviceDriverD3D12::_data_format_is_compressed(DataFormat p_format) {
	switch (p_format) {
		case DATA_FORMAT_BC1_RGB_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGB_SRGB_BLOCK:
		case DATA_FORMAT_BC1_RGBA_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGBA_SRGB_BLOCK:
		case DATA_FORMAT_BC2_UNORM_BLOCK:
		case DATA_FORMAT_BC2_SRGB_BLOCK:
		case DATA_FORMAT_BC3_UNORM_BLOCK:
		case DATA_FORMAT_BC3_SRGB_BLOCK:
		case DATA_FORMAT_BC4_UNORM_BLOCK:
		case DATA_FORMAT_BC4_SNORM_BLOCK:
		case DATA_FORMAT_BC5_UNORM_BLOCK:
		case DATA_FORMAT_BC5_SNORM_BLOCK:
		case DATA_FORMAT_BC6H_UFLOAT_BLOCK:
		case DATA_FORMAT_BC6H_SFLOAT_BLOCK:
		case DATA_FORMAT_BC7_UNORM_BLOCK:
		case DATA_FORMAT_BC7_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
		case DATA_FORMAT_EAC_R11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11_SNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_SNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x12_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x12_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_5x4_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_5x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_6x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_6x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x8_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x8_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x10_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_12x10_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_12x12_SFLOAT_BLOCK: // HDR variant.
			return true;
		default:
			return false;
	}
}

bool RenderingDeviceDriverD3D12::_unordered_access_supported_by_format(DataFormat p_format) {
	// Compressed formats don't support UAV.
	if (_data_format_is_compressed(p_format)) {
		return false;
	}

	switch (p_format) {
		case DATA_FORMAT_R4G4_UNORM_PACK8:
		case DATA_FORMAT_R4G4B4A4_UNORM_PACK16:
		case DATA_FORMAT_B4G4R4A4_UNORM_PACK16:
		case DATA_FORMAT_R5G6B5_UNORM_PACK16:
		case DATA_FORMAT_B5G6R5_UNORM_PACK16:
		case DATA_FORMAT_R5G5B5A1_UNORM_PACK16:
		case DATA_FORMAT_B5G5R5A1_UNORM_PACK16:
		case DATA_FORMAT_A1R5G5B5_UNORM_PACK16:
		case DATA_FORMAT_A8B8G8R8_UNORM_PACK32:
		case DATA_FORMAT_A8B8G8R8_SNORM_PACK32:
		case DATA_FORMAT_A8B8G8R8_USCALED_PACK32:
		case DATA_FORMAT_A8B8G8R8_SSCALED_PACK32:
		case DATA_FORMAT_A8B8G8R8_UINT_PACK32:
		case DATA_FORMAT_A8B8G8R8_SINT_PACK32:
		case DATA_FORMAT_A8B8G8R8_SRGB_PACK32:
		case DATA_FORMAT_A2R10G10B10_UNORM_PACK32:
		case DATA_FORMAT_A2R10G10B10_SNORM_PACK32:
		case DATA_FORMAT_A2R10G10B10_USCALED_PACK32:
		case DATA_FORMAT_A2R10G10B10_SSCALED_PACK32:
		case DATA_FORMAT_A2R10G10B10_UINT_PACK32:
		case DATA_FORMAT_A2R10G10B10_SINT_PACK32:
		case DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
		case DATA_FORMAT_A2B10G10R10_SNORM_PACK32:
		case DATA_FORMAT_A2B10G10R10_USCALED_PACK32:
		case DATA_FORMAT_A2B10G10R10_SSCALED_PACK32:
		case DATA_FORMAT_A2B10G10R10_UINT_PACK32:
		case DATA_FORMAT_A2B10G10R10_SINT_PACK32:
		case DATA_FORMAT_B10G11R11_UFLOAT_PACK32:
		case DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32:
		case DATA_FORMAT_X8_D24_UNORM_PACK32:
		case DATA_FORMAT_R10X6_UNORM_PACK16:
		case DATA_FORMAT_R10X6G10X6_UNORM_2PACK16:
		case DATA_FORMAT_R10X6G10X6B10X6A10X6_UNORM_4PACK16:
		case DATA_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16:
		case DATA_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16:
		case DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16:
		case DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
		case DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
		case DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
		case DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16:
		case DATA_FORMAT_R12X4_UNORM_PACK16:
		case DATA_FORMAT_R12X4G12X4_UNORM_2PACK16:
		case DATA_FORMAT_R12X4G12X4B12X4A12X4_UNORM_4PACK16:
		case DATA_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16:
		case DATA_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16:
		case DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
		case DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
		case DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16:
		case DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16:
		case DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
			return false;
		default:
			return true;
	}
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	// Using D3D12_RESOURCE_DESC1. Thanks to the layout, it's sliceable down to D3D12_RESOURCE_DESC if needed.
	CD3DX12_RESOURCE_DESC1 resource_desc = {};
	resource_desc.Dimension = RD_TEXTURE_TYPE_TO_D3D12_RESOURCE_DIMENSION[p_format.texture_type];
	resource_desc.Alignment = 0; // D3D12MA will override this to use a smaller alignment than the default if possible.

	resource_desc.Width = p_format.width;
	resource_desc.Height = p_format.height;
	resource_desc.DepthOrArraySize = p_format.depth * p_format.array_layers;
	resource_desc.MipLevels = p_format.mipmaps;

	// Format.
	bool cross_family_sharing = false;
	bool relaxed_casting_available = false;
	DXGI_FORMAT *relaxed_casting_formats = nullptr;
	uint32_t relaxed_casting_format_count = 0;
	{
		resource_desc.Format = RD_TO_D3D12_FORMAT[p_format.format].family;

		// If views of different families are wanted, special setup is needed for proper sharing among them.
		// If the driver reports relaxed casting is, leverage its new extended resource creation API (via D3D12MA).
		if (p_format.shareable_formats.size() && format_capabilities.relaxed_casting_supported) {
			relaxed_casting_available = true;
			relaxed_casting_formats = ALLOCA_ARRAY(DXGI_FORMAT, p_format.shareable_formats.size() + 1);
			relaxed_casting_formats[0] = RD_TO_D3D12_FORMAT[p_format.format].general_format;
			relaxed_casting_format_count++;
		}

		for (int i = 0; i < p_format.shareable_formats.size(); i++) {
			DataFormat curr_format = p_format.shareable_formats[i];
			String format_text = "'" + String(FORMAT_NAMES[p_format.format]) + "'";

			ERR_FAIL_COND_V_MSG(RD_TO_D3D12_FORMAT[curr_format].family == DXGI_FORMAT_UNKNOWN, TextureID(), "Format " + format_text + " is not supported.");

			if (RD_TO_D3D12_FORMAT[curr_format].family != RD_TO_D3D12_FORMAT[p_format.format].family) {
				cross_family_sharing = true;
			}

			if (relaxed_casting_available) {
				relaxed_casting_formats[relaxed_casting_format_count] = RD_TO_D3D12_FORMAT[curr_format].general_format;
				relaxed_casting_format_count++;
			}
		}

		if (cross_family_sharing && !relaxed_casting_available) {
			// Per https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_texture_layout.
			if (p_format.texture_type == TEXTURE_TYPE_1D) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a 1D texture.");
			}
			if (p_format.samples != TEXTURE_SAMPLES_1) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a multi-sample texture.");
			}
			if ((p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a depth-stencil texture.");
			}
			if (RD_TO_D3D12_FORMAT[p_format.format].family == DXGI_FORMAT_R32G32B32_TYPELESS) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for an R32G32B32 texture.");
			}
		}
	}

	// Usage.
	if ((p_format.usage_bits & TEXTURE_USAGE_COLOR_ATTACHMENT_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	} else {
		if ((p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_TO_BIT) && _unordered_access_supported_by_format(p_format.format)) {
			resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; // For clearing via UAV.
		}
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT)) {
		ERR_FAIL_COND_V_MSG(_data_format_is_compressed(p_format.format), TextureID(), "Storage textures are not supported for this format.");
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT)) {
		ERR_FAIL_V_MSG(TextureID(), "CPU readable textures are unsupported on D3D12.");
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_VRS_ATTACHMENT_BIT) && (p_format.usage_bits & TEXTURE_USAGE_VRS_FRAGMENT_SHADING_RATE_BIT)) {
		// For VRS images we can't use the typeless format.
		resource_desc.Format = DXGI_FORMAT_R8_UINT;
	}

	resource_desc.SampleDesc = {};
	DXGI_FORMAT format_to_test = (resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? RD_TO_D3D12_FORMAT[p_format.format].dsv_format : RD_TO_D3D12_FORMAT[p_format.format].general_format;
	if (!(resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
		resource_desc.SampleDesc.Count = MIN(
				_find_max_common_supported_sample_count(format_to_test),
				TEXTURE_SAMPLES_COUNT[p_format.samples]);
	} else {
		// No MSAA in D3D12 if storage. May have become possible recently where supported, though.
		resource_desc.SampleDesc.Count = 1;
	}
	resource_desc.SampleDesc.Quality = resource_desc.SampleDesc.Count == 1 ? 0 : DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN;

	// Create.

	D3D12MA::ALLOCATION_DESC allocation_desc = {};
	allocation_desc.HeapType = D3D12_HEAP_TYPE_DEFAULT;
	if ((resource_desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
		allocation_desc.ExtraHeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
	} else {
		allocation_desc.ExtraHeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
	}
	if ((resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
		allocation_desc.ExtraHeapFlags |= D3D12_HEAP_FLAG_ALLOW_SHADER_ATOMICS;
	}

	D3D12_RESOURCE_STATES initial_state = {};
	ID3D12Resource *texture = nullptr;
	ComPtr<ID3D12Resource> main_texture;
	ComPtr<D3D12MA::Allocation> allocation;
	static const FLOAT black[4] = {};
	D3D12_CLEAR_VALUE clear_value = CD3DX12_CLEAR_VALUE(RD_TO_D3D12_FORMAT[p_format.format].general_format, black);
	D3D12_CLEAR_VALUE *clear_value_ptr = (resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? &clear_value : nullptr;
	{
		HRESULT res = E_FAIL;
		if (barrier_capabilities.enhanced_barriers_supported || (cross_family_sharing && relaxed_casting_available)) {
			// Create with undefined layout if enhanced barriers are supported. Leave as common otherwise for interop with legacy barriers.
			D3D12_BARRIER_LAYOUT initial_layout = barrier_capabilities.enhanced_barriers_supported ? D3D12_BARRIER_LAYOUT_UNDEFINED : D3D12_BARRIER_LAYOUT_COMMON;
			res = allocator->CreateResource3(
					&allocation_desc,
					&resource_desc,
					initial_layout,
					clear_value_ptr,
					relaxed_casting_format_count,
					relaxed_casting_formats,
					allocation.GetAddressOf(),
					IID_PPV_ARGS(main_texture.GetAddressOf()));
			initial_state = D3D12_RESOURCE_STATE_COMMON;
		} else {
			res = allocator->CreateResource(
					&allocation_desc,
					(D3D12_RESOURCE_DESC *)&resource_desc,
					D3D12_RESOURCE_STATE_COMMON,
					clear_value_ptr,
					allocation.GetAddressOf(),
					IID_PPV_ARGS(main_texture.GetAddressOf()));
			initial_state = D3D12_RESOURCE_STATE_COMMON;
		}
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), TextureID(), "CreateResource failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		texture = main_texture.Get();
	}

	// Describe views.

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
		srv_desc.ViewDimension = p_format.samples == TEXTURE_SAMPLES_1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[p_format.texture_type] : RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[p_format.texture_type];
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(p_view);

		switch (srv_desc.ViewDimension) {
			case D3D12_SRV_DIMENSION_TEXTURE1D: {
				srv_desc.Texture1D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
				srv_desc.Texture1DArray.MipLevels = p_format.mipmaps;
				srv_desc.Texture1DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2D: {
				srv_desc.Texture2D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
				srv_desc.Texture2DArray.MipLevels = p_format.mipmaps;
				srv_desc.Texture2DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
				srv_desc.Texture2DMSArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
				srv_desc.TextureCubeArray.MipLevels = p_format.mipmaps;
				srv_desc.TextureCubeArray.NumCubes = p_format.array_layers / 6;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE3D: {
				srv_desc.Texture3D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBE: {
				srv_desc.TextureCube.MipLevels = p_format.mipmaps;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC main_uav_desc = {};
	{
		main_uav_desc.Format = RD_TO_D3D12_FORMAT[p_format.format].general_format;
		main_uav_desc.ViewDimension = p_format.samples == TEXTURE_SAMPLES_1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[p_format.texture_type] : D3D12_UAV_DIMENSION_UNKNOWN;

		switch (main_uav_desc.ViewDimension) {
			case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
				main_uav_desc.Texture1DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
				// Either for an actual 2D texture array, cubemap or cubemap array.
				main_uav_desc.Texture2DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE3D: {
				main_uav_desc.Texture3D.WSize = p_format.depth;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = main_uav_desc;
	uav_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = texture;
	tex_info->owner_info.resource = main_texture;
	tex_info->owner_info.allocation = allocation;
	tex_info->owner_info.states.subresource_states.resize(p_format.mipmaps * p_format.array_layers);
	tex_info->owner_info.states.subresource_layouts.resize(p_format.mipmaps * p_format.array_layers);
	const D3D12_BARRIER_LAYOUT tracked_initial_layout = barrier_capabilities.enhanced_barriers_supported ? D3D12_BARRIER_LAYOUT_UNDEFINED : D3D12_BARRIER_LAYOUT_COMMON;
	for (uint32_t i = 0; i < tex_info->owner_info.states.subresource_states.size(); i++) {
		tex_info->owner_info.states.subresource_states[i] = initial_state;
		tex_info->owner_info.states.subresource_layouts[i] = tracked_initial_layout;
	}
	tex_info->states_ptr = &tex_info->owner_info.states;
	tex_info->format = p_format.format;
	GODOT_GCC_WARNING_PUSH_AND_IGNORE("-Wstrict-aliasing")
	tex_info->desc = *(CD3DX12_RESOURCE_DESC *)&resource_desc;
	GODOT_GCC_WARNING_POP
	tex_info->base_layer = 0;
	tex_info->layers = resource_desc.ArraySize();
	tex_info->base_mip = 0;
	tex_info->mipmaps = resource_desc.MipLevels;
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;

	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	ID3D12Resource *texture = (ID3D12Resource *)p_native_texture;

#if defined(_MSC_VER) || !defined(_WIN32)
	const D3D12_RESOURCE_DESC base_resource_desc = texture->GetDesc();
#else
	D3D12_RESOURCE_DESC base_resource_desc;
	texture->GetDesc(&base_resource_desc);
#endif
	CD3DX12_RESOURCE_DESC resource_desc(base_resource_desc);
	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
		srv_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[p_type] : RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[p_type];
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(TextureView{ p_format });

		switch (srv_desc.ViewDimension) {
			case D3D12_SRV_DIMENSION_TEXTURE1D: {
				srv_desc.Texture1D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
				srv_desc.Texture1DArray.MipLevels = resource_desc.MipLevels;
				srv_desc.Texture1DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2D: {
				srv_desc.Texture2D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
				srv_desc.Texture2DArray.MipLevels = resource_desc.MipLevels;
				srv_desc.Texture2DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
				srv_desc.Texture2DMSArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
				srv_desc.TextureCubeArray.MipLevels = resource_desc.MipLevels;
				srv_desc.TextureCubeArray.NumCubes = p_array_layers / 6;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE3D: {
				srv_desc.Texture3D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBE: {
				srv_desc.TextureCube.MipLevels = resource_desc.MipLevels;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	{
		uav_desc.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
		uav_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[p_type] : D3D12_UAV_DIMENSION_UNKNOWN;

		switch (uav_desc.ViewDimension) {
			case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
				uav_desc.Texture1DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
				// Either for an actual 2D texture array, cubemap or cubemap array.
				uav_desc.Texture2DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE3D: {
				uav_desc.Texture3D.WSize = resource_desc.Depth();
			} break;
			default: {
			}
		}
	}

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = texture;
	tex_info->owner_info.resource = nullptr; // Not allocated by us.
	tex_info->owner_info.allocation = nullptr; // Not allocated by us.
	tex_info->owner_info.states.subresource_states.resize(resource_desc.MipLevels * p_array_layers);
	tex_info->owner_info.states.subresource_layouts.resize(resource_desc.MipLevels * p_array_layers);
	const D3D12_BARRIER_LAYOUT ext_initial_layout = !p_depth_stencil ? D3D12_BARRIER_LAYOUT_RENDER_TARGET : D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
	for (uint32_t i = 0; i < tex_info->owner_info.states.subresource_states.size(); i++) {
		tex_info->owner_info.states.subresource_states[i] = !p_depth_stencil ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE;
		tex_info->owner_info.states.subresource_layouts[i] = ext_initial_layout;
	}
	tex_info->states_ptr = &tex_info->owner_info.states;
	tex_info->format = p_format;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#endif
	tex_info->desc = *(CD3DX12_RESOURCE_DESC *)&resource_desc;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
	tex_info->base_layer = 0;
	tex_info->layers = p_array_layers;
	tex_info->base_mip = 0;
	tex_info->mipmaps = resource_desc.MipLevels;
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;
#ifdef DEBUG_ENABLED
	tex_info->created_from_extension = true;
#endif
	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	return _texture_create_shared_from_slice(p_original_texture, p_view, (TextureSliceType)-1, 0, 0, 0, 0);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	return _texture_create_shared_from_slice(p_original_texture, p_view, p_slice_type, p_layer, p_layers, p_mipmap, p_mipmaps);
}

RDD::TextureID RenderingDeviceDriverD3D12::_texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	TextureInfo *owner_tex_info = (TextureInfo *)p_original_texture.id;
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V(!owner_tex_info->owner_info.allocation, TextureID());
#endif

	ComPtr<ID3D12Resource> new_texture;
	ComPtr<D3D12MA::Allocation> new_allocation;
	ID3D12Resource *resource = owner_tex_info->resource;
	CD3DX12_RESOURCE_DESC new_tex_resource_desc = owner_tex_info->desc;

	// Describe views.

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = owner_tex_info->view_descs.srv;
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(p_view);
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = owner_tex_info->view_descs.uav;
	{
		uav_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
	}

	if (p_slice_type != (TextureSliceType)-1) {
		// Complete description with slicing.

		switch (p_slice_type) {
			case TEXTURE_SLICE_2D: {
				if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && p_layer == 0) {
					srv_desc.Texture2D.MostDetailedMip = p_mipmap;
					srv_desc.Texture2D.MipLevels = p_mipmaps;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D);
					uav_desc.Texture1D.MipSlice = p_mipmap;
				} else if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS && p_layer == 0) {
					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN);
				} else if ((srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY || (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && p_layer)) || srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
					srv_desc.Texture2DArray.MostDetailedMip = p_mipmap;
					srv_desc.Texture2DArray.MipLevels = p_mipmaps;
					srv_desc.Texture2DArray.FirstArraySlice = p_layer;
					srv_desc.Texture2DArray.ArraySize = 1;
					srv_desc.Texture2DArray.PlaneSlice = 0;
					srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;

					uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 1;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else if ((srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY || (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS && p_layer))) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
					srv_desc.Texture2DMSArray.FirstArraySlice = p_layer;
					srv_desc.Texture2DMSArray.ArraySize = 1;

					uav_desc.ViewDimension = D3D12_UAV_DIMENSION_UNKNOWN;
				} else {
					DEV_ASSERT(false);
				}
			} break;
			case TEXTURE_SLICE_CUBEMAP: {
				if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || p_layer == 0) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
					srv_desc.TextureCube.MostDetailedMip = p_mipmap;
					srv_desc.TextureCube.MipLevels = p_mipmaps;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 6;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY || p_layer != 0) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
					srv_desc.TextureCubeArray.MostDetailedMip = p_mipmap;
					srv_desc.TextureCubeArray.MipLevels = p_mipmaps;
					srv_desc.TextureCubeArray.First2DArrayFace = p_layer;
					srv_desc.TextureCubeArray.NumCubes = 1;
					srv_desc.TextureCubeArray.ResourceMinLODClamp = 0.0f;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 6;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else {
					DEV_ASSERT(false);
				}
			} break;
			case TEXTURE_SLICE_3D: {
				DEV_ASSERT(srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D);
				srv_desc.Texture3D.MostDetailedMip = p_mipmap;
				srv_desc.Texture3D.MipLevels = p_mipmaps;

				DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D);
				uav_desc.Texture3D.MipSlice = p_mipmap;
				uav_desc.Texture3D.WSize = -1;
			} break;
			case TEXTURE_SLICE_2D_ARRAY: {
				DEV_ASSERT(srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY);
				srv_desc.Texture2DArray.MostDetailedMip = p_mipmap;
				srv_desc.Texture2DArray.MipLevels = p_mipmaps;
				srv_desc.Texture2DArray.FirstArraySlice = p_layer;
				srv_desc.Texture2DArray.ArraySize = p_layers;

				DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
				uav_desc.Texture2DArray.MipSlice = p_mipmap;
				uav_desc.Texture2DArray.FirstArraySlice = p_layer;
				uav_desc.Texture2DArray.ArraySize = p_layers;
			} break;
			default:
				break;
		}
	}

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = resource;
	tex_info->states_ptr = owner_tex_info->states_ptr;
	tex_info->format = p_view.format;
	tex_info->desc = new_tex_resource_desc;
	if (p_slice_type == (TextureSliceType)-1) {
		tex_info->base_layer = owner_tex_info->base_layer;
		tex_info->layers = owner_tex_info->layers;
		tex_info->base_mip = owner_tex_info->base_mip;
		tex_info->mipmaps = owner_tex_info->mipmaps;
	} else {
		tex_info->base_layer = p_layer;
		tex_info->layers = p_layers;
		tex_info->base_mip = p_mipmap;
		tex_info->mipmaps = p_mipmaps;
	}
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;
	tex_info->main_texture = owner_tex_info;

	return TextureID(tex_info);
}

void RenderingDeviceDriverD3D12::texture_free(TextureID p_texture) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	VersatileResource::free(resources_allocator, tex_info);
}

uint64_t RenderingDeviceDriverD3D12::texture_get_allocation_size(TextureID p_texture) {
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
	return tex_info->owner_info.allocation ? tex_info->owner_info.allocation->GetSize() : 0;
}

void RenderingDeviceDriverD3D12::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;

	UINT plane = _compute_plane_slice(tex_info->format, p_subresource.aspect);
	UINT subresource = tex_info->desc.CalcSubresource(p_subresource.mipmap, p_subresource.layer, plane);

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT64 subresource_total_size = 0;
	device->GetCopyableFootprints(
			&tex_info->desc,
			subresource,
			1,
			0,
			&footprint,
			nullptr,
			nullptr,
			&subresource_total_size);

	*r_layout = {};
	r_layout->size = subresource_total_size;
	r_layout->row_pitch = footprint.Footprint.RowPitch;
}

Vector<uint8_t> RenderingDeviceDriverD3D12::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "Cannot get texture data. CPU readable textures are unsupported on D3D12.");
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverD3D12::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	if (p_cpu_readable) {
		// CPU readable textures are unsupported on D3D12.
		return 0;
	}

	D3D12_FEATURE_DATA_FORMAT_SUPPORT srv_rtv_support = {};
	srv_rtv_support.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
	if (srv_rtv_support.Format != DXGI_FORMAT_UNKNOWN) { // Some implementations (i.e., vkd3d-proton) error out instead of returning empty.
		HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &srv_rtv_support, sizeof(srv_rtv_support));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	D3D12_FEATURE_DATA_FORMAT_SUPPORT &uav_support = srv_rtv_support; // Fine for now.

	D3D12_FEATURE_DATA_FORMAT_SUPPORT dsv_support = {};
	dsv_support.Format = RD_TO_D3D12_FORMAT[p_format].dsv_format;
	if (dsv_support.Format != DXGI_FORMAT_UNKNOWN) { // See above.
		HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &dsv_support, sizeof(dsv_support));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Everything supported by default makes an all-or-nothing check easier for the caller.
	BitField<RDD::TextureUsageBits> supported = INT64_MAX;

	// Per https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_format_support1,
	// as long as the resource can be used as a texture, Sample() will work with point filter at least.
	// However, we've empirically found that checking for at least D3D12_FORMAT_SUPPORT1_SHADER_LOAD is needed.
	// That's almost good for integer formats. The problem is that theoretically there may be
	// float formats that support LOAD but not SAMPLE fully, so this check will not detect
	// such a flaw in the format. Linearly interpolated sampling would just not work on them.
	if (!(srv_rtv_support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) ||
			RD_TO_D3D12_FORMAT[p_format].general_format == DXGI_FORMAT_UNKNOWN) {
		supported.clear_flag(TEXTURE_USAGE_SAMPLING_BIT);
	}

	if (!(srv_rtv_support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
		supported.clear_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	}
	if (!(dsv_support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
		supported.clear_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	}
	if (!(uav_support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) { // Maybe check LOAD/STORE, too?
		supported.clear_flag(TEXTURE_USAGE_STORAGE_BIT);
	}
	if (!(uav_support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD)) { // Check a basic atomic at least.
		supported.clear_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
	}
	if (RD_TO_D3D12_FORMAT[p_format].general_format != DXGI_FORMAT_R8_UINT) {
		supported.clear_flag(TEXTURE_USAGE_VRS_ATTACHMENT_BIT);
	}

	// GodotNext: rd_atomics64 (#175). Shaders see one 64-bit texel in an R64_UINT texture, so its
	// R32G32_UINT format serves storage images and copies only. Typed UAVs of that format have no
	// 32-bit atomics, so the atomic usage comes from the 64-bit image feature alone.
	if (p_format == DATA_FORMAT_R64_UINT) {
		supported.clear_flag(TEXTURE_USAGE_SAMPLING_BIT);
		supported.clear_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
		supported.clear_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		supported.clear_flag(TEXTURE_USAGE_INPUT_ATTACHMENT_BIT);
		if (has_feature(SUPPORTS_IMAGE_INT64_ATOMICS)) {
			supported.set_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
		} else {
			supported.clear_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
		}
	}

	return supported;
}

bool RenderingDeviceDriverD3D12::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;

	if (format_capabilities.relaxed_casting_supported) {
		// Relaxed casting is supported, there should be no need to check for format family compatibility.
		return true;
	} else {
		TextureInfo *tex_info = (TextureInfo *)p_texture.id;
		if (tex_info->format == DATA_FORMAT_R16_UINT && p_format == DATA_FORMAT_R4G4B4A4_UNORM_PACK16) {
			// Specific cases that require buffer reinterpretation.
			r_raw_reinterpretation = true;
			return false;
		} else if (RD_TO_D3D12_FORMAT[tex_info->format].family != RD_TO_D3D12_FORMAT[p_format].family) {
			// Format family is different but copying resources directly is possible.
			return false;
		} else {
			// Format family is the same and the view can just cast the format.
			return true;
		}
	}
}

/*****************/
/**** SAMPLER ****/
/*****************/

static const D3D12_TEXTURE_ADDRESS_MODE RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[RDD::SAMPLER_REPEAT_MODE_MAX] = {
	D3D12_TEXTURE_ADDRESS_MODE_WRAP,
	D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
	D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
	D3D12_TEXTURE_ADDRESS_MODE_BORDER,
	D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
};

static const FLOAT RD_TO_D3D12_SAMPLER_BORDER_COLOR[RDD::SAMPLER_BORDER_COLOR_MAX][4] = {
	{ 0, 0, 0, 0 },
	{ 0, 0, 0, 0 },
	{ 0, 0, 0, 1 },
	{ 0, 0, 0, 1 },
	{ 1, 1, 1, 1 },
	{ 1, 1, 1, 1 },
};

RDD::SamplerID RenderingDeviceDriverD3D12::sampler_create(const SamplerState &p_state) {
	uint32_t slot = UINT32_MAX;

	if (samplers.is_empty()) {
		// Adding a seemigly busy slot 0 makes things easier elsewhere.
		samplers.push_back({});
		samplers.push_back({});
		slot = 1;
	} else {
		for (uint32_t i = 1; i < samplers.size(); i++) {
			if ((int)samplers[i].Filter == INT_MAX) {
				slot = i;
				break;
			}
		}
		if (slot == UINT32_MAX) {
			slot = samplers.size();
			samplers.push_back({});
		}
	}

	D3D12_SAMPLER_DESC &sampler_desc = samplers[slot];

	// D3D12 does not support anisotropic nearest filtering.
	bool use_anisotropy = p_state.use_anisotropy && p_state.min_filter == RDD::SAMPLER_FILTER_LINEAR && p_state.mag_filter == RDD::SAMPLER_FILTER_LINEAR;

	// Nearest mipmap is a separate D3D12 capability.
	if (!sampler_capabilities.aniso_filter_with_point_mip_supported && p_state.mip_filter == RDD::SAMPLER_FILTER_NEAREST) {
		use_anisotropy = false;
	}

	D3D12_FILTER_REDUCTION_TYPE reduction_type = p_state.enable_compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;

	if (use_anisotropy) {
		if (p_state.mip_filter == RDD::SAMPLER_FILTER_NEAREST) {
			// This path is never going to be taken if the capability is unsupported.
			sampler_desc.Filter = D3D12_ENCODE_MIN_MAG_ANISOTROPIC_MIP_POINT_FILTER(reduction_type);
		} else {
			sampler_desc.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction_type);
		}
		sampler_desc.MaxAnisotropy = p_state.anisotropy_max;
	} else {
		static const D3D12_FILTER_TYPE RD_FILTER_TYPE_TO_D3D12[] = {
			D3D12_FILTER_TYPE_POINT, // SAMPLER_FILTER_NEAREST.
			D3D12_FILTER_TYPE_LINEAR, // SAMPLER_FILTER_LINEAR.
		};
		sampler_desc.Filter = D3D12_ENCODE_BASIC_FILTER(
				RD_FILTER_TYPE_TO_D3D12[p_state.min_filter],
				RD_FILTER_TYPE_TO_D3D12[p_state.mag_filter],
				RD_FILTER_TYPE_TO_D3D12[p_state.mip_filter],
				reduction_type);
	}

	sampler_desc.AddressU = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_u];
	sampler_desc.AddressV = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_v];
	sampler_desc.AddressW = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_w];

	for (int i = 0; i < 4; i++) {
		sampler_desc.BorderColor[i] = RD_TO_D3D12_SAMPLER_BORDER_COLOR[p_state.border_color][i];
	}

	sampler_desc.MinLOD = p_state.min_lod;
	sampler_desc.MaxLOD = p_state.max_lod;
	sampler_desc.MipLODBias = p_state.lod_bias;

	sampler_desc.ComparisonFunc = p_state.enable_compare ? RD_TO_D3D12_COMPARE_OP[p_state.compare_op] : D3D12_COMPARISON_FUNC_NEVER;

	// TODO: Emulate somehow?
	if (p_state.unnormalized_uvw) {
		WARN_PRINT("Creating a sampler with unnormalized UVW, which is not supported.");
	}

	return SamplerID(slot);
}

void RenderingDeviceDriverD3D12::sampler_free(SamplerID p_sampler) {
	samplers[p_sampler.id].Filter = (D3D12_FILTER)INT_MAX;
}

bool RenderingDeviceDriverD3D12::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	D3D12_FEATURE_DATA_FORMAT_SUPPORT srv_rtv_support = {};
	srv_rtv_support.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &srv_rtv_support, sizeof(srv_rtv_support));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return (srv_rtv_support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE);
}

/**********************/
/**** VERTEX ARRAY ****/
/**********************/

RDD::VertexFormatID RenderingDeviceDriverD3D12::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	VertexFormatInfo *vf_info = VersatileResource::allocate<VertexFormatInfo>(resources_allocator);
	vf_info->input_elem_descs.resize(p_vertex_attribs.size());

	uint32_t max_binding = 0;
	for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
		D3D12_INPUT_ELEMENT_DESC &input_element_desc = vf_info->input_elem_descs[i];
		const VertexAttribute &vertex_attrib = p_vertex_attribs[i];
		const VertexAttributeBinding &vertex_binding = p_vertex_bindings[vertex_attrib.binding];

		input_element_desc = {};
		input_element_desc.SemanticName = "TEXCOORD";
		input_element_desc.SemanticIndex = vertex_attrib.location;
		input_element_desc.Format = RD_TO_D3D12_FORMAT[vertex_attrib.format].general_format;
		input_element_desc.InputSlot = vertex_attrib.binding;
		input_element_desc.AlignedByteOffset = vertex_attrib.offset;
		if (vertex_binding.frequency == VERTEX_FREQUENCY_INSTANCE) {
			input_element_desc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
			input_element_desc.InstanceDataStepRate = 1;
		} else {
			input_element_desc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
			input_element_desc.InstanceDataStepRate = 0;
		}

		max_binding = MAX(max_binding, vertex_attrib.binding + 1);
	}

	vf_info->vertex_buffer_strides.resize(max_binding);
	for (const VertexAttributeBindingsMap::KV &vertex_binding_pair : p_vertex_bindings) {
		vf_info->vertex_buffer_strides[vertex_binding_pair.key] = vertex_binding_pair.value.stride;
	}

	return VertexFormatID(vf_info);
}

void RenderingDeviceDriverD3D12::vertex_format_free(VertexFormatID p_vertex_format) {
	VertexFormatInfo *vf_info = (VertexFormatInfo *)p_vertex_format.id;
	VersatileResource::free(resources_allocator, vf_info);
}

/******************/
/**** BARRIERS ****/
/******************/

static D3D12_BARRIER_ACCESS _rd_texture_layout_access_mask(RDD::TextureLayout p_texture_layout) {
	switch (p_texture_layout) {
		case RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL:
			return D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		case RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RENDER_TARGET;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			// GodotNext: rd_readonly_depth (#301). Shared read-only depth layout supports both
			// Direct-queue read-only DSV and Direct/Compute SRV reads.
			return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL:
			return D3D12_BARRIER_ACCESS_COPY_SOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL:
			return D3D12_BARRIER_ACCESS_COPY_DEST;
		case RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
		case RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RESOLVE_DEST;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL:
			DEV_ASSERT(false && "Fragment density maps are not supported in D3D12.");
			return D3D12_BARRIER_ACCESS_NO_ACCESS;
		default:
			return D3D12_BARRIER_ACCESS_NO_ACCESS;
	}
}

static void _rd_access_to_d3d12_and_mask(BitField<RDD::BarrierAccessBits> p_access, RDD::TextureLayout p_texture_layout, D3D12_BARRIER_ACCESS &r_access, D3D12_BARRIER_SYNC &r_sync_mask) {
	r_access = D3D12_BARRIER_ACCESS_COMMON;
	r_sync_mask = D3D12_BARRIER_SYNC_ALL;

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
		r_sync_mask |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INDEX_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_INDEX_BUFFER;
		r_sync_mask |= D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_DRAW;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_VERTEX_ATTRIBUTE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_VERTEX_BUFFER;
		r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_UNIFORM_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_CONSTANT_BUFFER;
		r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
				D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INPUT_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_RENDER_TARGET;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_COPY_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_COPY;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_COPY_DEST;
		r_sync_mask |= D3D12_BARRIER_SYNC_COPY;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_RESOLVE;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RESOLVE_DEST;
		r_sync_mask |= D3D12_BARRIER_SYNC_RESOLVE;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING;
	}

	const D3D12_BARRIER_SYNC unordered_access_mask = D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
			D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW |
			D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO; // GodotNext: d3d12_dxr (#118)

	if (p_access.has_flag(RDD::BARRIER_ACCESS_STORAGE_CLEAR_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		r_sync_mask |= unordered_access_mask;
	}

	// These access bits only have compatibility with certain layouts unlike in Vulkan where they imply specific operations in the same layout.
	if (p_access.has_flag(RDD::BARRIER_ACCESS_SHADER_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		r_sync_mask |= unordered_access_mask;
	} else if (p_access.has_flag(RDD::BARRIER_ACCESS_SHADER_READ_BIT)) {
		if (p_texture_layout == RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL) {
			// Unordered access must be enforced if the texture is using the storage layout.
			r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
			r_sync_mask |= unordered_access_mask;
		} else {
			r_access |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
			r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING;
			// GodotNext: d3d12_dxr (#118). Acceleration-structure builds read their vertex, index and
			// instance inputs as shader resources.
			r_sync_mask |= D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
		}
	}

	// GodotNext: d3d12_dxr (#118). The sync scopes the Enhanced Barriers specification allows with each
	// acceleration-structure access: shader stages only through COMPUTE_SHADING, RAYTRACING or
	// ALL_SHADING, plus the build, copy and (for reads) postbuild-info scopes.
	if (p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
		r_sync_mask |= D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_ALL_SHADING |
				D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE |
				D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
		r_sync_mask |= D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_ALL_SHADING |
				D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) || p_access.has_flag(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_RENDER_TARGET;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
	} else if (p_access.has_flag(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
	}
}

static void _rd_stages_to_d3d12(BitField<RDD::PipelineStageBits> p_stages, D3D12_BARRIER_SYNC &r_sync) {
	if (p_stages.has_flag(RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT)) {
		r_sync = D3D12_BARRIER_SYNC_ALL;
	} else {
		if (p_stages.has_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_VERTEX_INPUT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_INDEX_INPUT;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_VERTEX_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_GEOMETRY_SHADER_BIT)) {
			// There's no granularity for tessellation or geometry stages. The specification defines it as part of vertex shading.
			r_sync |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
		}

		// GodotNext: rd_mesh_shaders (#178). Likewise for the amplification and mesh stages, which precede pixel shading.
		if (p_stages.has_flag(RDD::PIPELINE_STAGE_TASK_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_MESH_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_PIXEL_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)) {
			// Covers both read and write operations for depth stencil.
			r_sync |= D3D12_BARRIER_SYNC_DEPTH_STENCIL;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RENDER_TARGET;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_COMPUTE_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COPY_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_COPY;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_RESOLVE_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RESOLVE;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_ALL_GRAPHICS_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_DRAW;
		}

		// GodotNext: d3d12_dxr (#118). RenderingDevice runs acceleration-structure builds, compaction
		// copies and compacted-size queries in this stage.
		if (p_stages.has_flag(RDD::PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_RAY_TRACING_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RAYTRACING;
		}
	}
}

static void _rd_stages_and_access_to_d3d12(BitField<RDD::PipelineStageBits> p_stages, RDD::TextureLayout p_texture_layout, BitField<RDD::BarrierAccessBits> p_access, D3D12_BARRIER_SYNC &r_sync, D3D12_BARRIER_ACCESS &r_access) {
	D3D12_BARRIER_SYNC sync_mask;
	r_sync = D3D12_BARRIER_SYNC_NONE;

	if (p_texture_layout == RDD::TEXTURE_LAYOUT_UNDEFINED) {
		// Undefined texture layouts are a special case where no access bits or synchronization scopes are allowed.
		r_access = D3D12_BARRIER_ACCESS_NO_ACCESS;
		return;
	}

	// Convert access bits to the D3D12 barrier access bits.
	_rd_access_to_d3d12_and_mask(p_access, p_texture_layout, r_access, sync_mask);

	if (p_texture_layout != RDD::TEXTURE_LAYOUT_MAX) {
		// Only allow the access bits compatible with the texture layout.
		r_access &= _rd_texture_layout_access_mask(p_texture_layout);
	}

	// Convert stage bits to the D3D12 synchronization scope bits.
	_rd_stages_to_d3d12(p_stages, r_sync);

	// GodotNext: d3d12_dxr (#118). Ray queries in vertex or pixel shaders read acceleration structures
	// in ALL_SHADING, the only graphics scope those accesses allow. Include SHADER_RESOURCE alongside
	// RAYTRACING_ACCELERATION_STRUCTURE_READ so graphics-stage shader caches invalidate before a
	// vertex/pixel ray query reads a freshly built acceleration structure.
	if ((p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT) || p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT)) && (r_sync & (D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_DRAW))) {
		r_sync |= D3D12_BARRIER_SYNC_ALL_SHADING;
		if (p_texture_layout == RDD::TEXTURE_LAYOUT_MAX && p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT)) {
			r_access |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		}
	}

	// Only enable synchronization stages compatible with the access bits that were used.
	r_sync &= sync_mask;

	// GodotNext: rd_readonly_depth (#301). D3D12 Enhanced Barriers requires every access bit in
	// r_access to have at least one matching sync bit in r_sync. When the shared read-only depth
	// layout combines DEPTH_STENCIL_READ and SHADER_RESOURCE, guarantee both sync scopes are present.
	if (r_sync != D3D12_BARRIER_SYNC_NONE && r_sync != D3D12_BARRIER_SYNC_ALL) {
		if ((r_access & D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ) && !(r_sync & (D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL))) {
			r_sync |= D3D12_BARRIER_SYNC_DEPTH_STENCIL;
		}
		if ((r_access & D3D12_BARRIER_ACCESS_SHADER_RESOURCE) && !(r_sync & (D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_RAYTRACING))) {
			r_sync |= D3D12_BARRIER_SYNC_ALL_SHADING;
		}
	}

	if (r_sync == D3D12_BARRIER_SYNC_NONE) {
		if (p_access.is_empty()) {
			// No valid synchronization scope was defined and no access in particular is required.
			r_access = D3D12_BARRIER_ACCESS_NO_ACCESS;
		} else {
			// Access is required but the synchronization scope wasn't compatible. We fall back to the global synchronization scope and access.
			r_sync = D3D12_BARRIER_SYNC_ALL;
			r_access = D3D12_BARRIER_ACCESS_COMMON;
		}
	}
}

static D3D12_BARRIER_LAYOUT _rd_texture_layout_to_d3d12_barrier_layout(RDD::TextureLayout p_texture_layout, D3D12_COMMAND_LIST_TYPE p_list_type) {
	// Copy queues can only use COMMON or UNDEFINED layouts - they don't support COPY_SOURCE/COPY_DEST with enhanced barriers.
	if (p_list_type == D3D12_COMMAND_LIST_TYPE_COPY) {
		switch (p_texture_layout) {
			case RDD::TEXTURE_LAYOUT_UNDEFINED:
				return D3D12_BARRIER_LAYOUT_UNDEFINED;
			default:
				// All other layouts must be COMMON for copy queues.
				return D3D12_BARRIER_LAYOUT_COMMON;
		}
	}

	switch (p_texture_layout) {
		case RDD::TEXTURE_LAYOUT_UNDEFINED:
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
		case RDD::TEXTURE_LAYOUT_GENERAL:
			return D3D12_BARRIER_LAYOUT_COMMON;
		case RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
		case RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RENDER_TARGET;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			// GodotNext: rd_readonly_depth (#301). Per D3D12 Enhanced Barriers specification,
			// DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE supports both direct-queue
			// DEPTH_STENCIL_READ and direct/compute SHADER_RESOURCE without a layout transition
			// (transitions into and out of it run on the direct queue only).
			return D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE;
		case RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_COPY_SOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_COPY_DEST;
		case RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE;
		case RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RESOLVE_DEST;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL:
			DEV_ASSERT(false && "Fragment density maps are not supported in D3D12.");
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
		default:
			DEV_ASSERT(false && "Unknown texture layout.");
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
	}
}

void RenderingDeviceDriverD3D12::command_pipeline_barrier(CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<RDD::MemoryAccessBarrier> p_memory_barriers,
		VectorView<RDD::BufferBarrier> p_buffer_barriers,
		VectorView<RDD::TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	if (!barrier_capabilities.enhanced_barriers_supported) {
		// Enhanced barriers are a requirement for this function.
		return;
	}

	if (p_memory_barriers.size() == 0 && p_buffer_barriers.size() == 0 && p_texture_barriers.size() == 0 && p_acceleration_structure_barriers.size() == 0) {
		// At least one barrier must be present in the arguments.
		return;
	}

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)(p_cmd_buffer.id);

	// Convert the RDD barriers to D3D12 enhanced barriers.
	thread_local LocalVector<D3D12_GLOBAL_BARRIER> global_barriers;
	thread_local LocalVector<D3D12_BUFFER_BARRIER> buffer_barriers;
	thread_local LocalVector<D3D12_TEXTURE_BARRIER> texture_barriers;
	global_barriers.clear();
	buffer_barriers.clear();
	texture_barriers.clear();

	D3D12_GLOBAL_BARRIER global_barrier = {};
	for (uint32_t i = 0; i < p_memory_barriers.size(); i++) {
		const MemoryAccessBarrier &memory_barrier = p_memory_barriers[i];
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, memory_barrier.src_access, global_barrier.SyncBefore, global_barrier.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, memory_barrier.dst_access, global_barrier.SyncAfter, global_barrier.AccessAfter);
		global_barriers.push_back(global_barrier);
	}

	D3D12_BUFFER_BARRIER buffer_barrier_d3d12 = {};
	buffer_barrier_d3d12.Offset = 0;
	buffer_barrier_d3d12.Size = UINT64_MAX; // The specification says this must be the size of the buffer barrier.
	for (uint32_t i = 0; i < p_buffer_barriers.size(); i++) {
		const BufferBarrier &buffer_barrier_rd = p_buffer_barriers[i];
		const BufferInfo *buffer_info = (const BufferInfo *)(buffer_barrier_rd.buffer.id);
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, buffer_barrier_rd.src_access, buffer_barrier_d3d12.SyncBefore, buffer_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, buffer_barrier_rd.dst_access, buffer_barrier_d3d12.SyncAfter, buffer_barrier_d3d12.AccessAfter);
		buffer_barrier_d3d12.pResource = buffer_info->resource;
		buffer_barriers.push_back(buffer_barrier_d3d12);
	}

	// GodotNext: d3d12_dxr (#118). An acceleration-structure barrier is a buffer barrier on the buffer
	// that holds the structure, with the acceleration-structure accesses and scopes.
	for (uint32_t i = 0; i < p_acceleration_structure_barriers.size(); i++) {
		const AccelerationStructureBarrier &as_barrier_rd = p_acceleration_structure_barriers[i];
		const AccelerationStructureInfo *as_info = (const AccelerationStructureInfo *)(as_barrier_rd.acceleration_structure.id);
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, as_barrier_rd.src_access, buffer_barrier_d3d12.SyncBefore, buffer_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, as_barrier_rd.dst_access, buffer_barrier_d3d12.SyncAfter, buffer_barrier_d3d12.AccessAfter);
		buffer_barrier_d3d12.pResource = ((const BufferInfo *)as_info->buffer.id)->resource;
		buffer_barriers.push_back(buffer_barrier_d3d12);
	}

	for (uint32_t i = 0; i < p_texture_barriers.size(); i++) {
		// GodotNext: d3d12_gpu_based_validation (#204). Zero-initialize every texture barrier inside
		// the loop so partial-subresource fields (FirstArraySlice, NumArraySlices, FirstPlane,
		// NumPlanes) from an earlier barrier cannot leak into a subsequent covers_all barrier
		// (IndexOrFirstMipLevel = 0xffffffff, NumMipLevels = 0), which D3D12 GBV otherwise rejects.
		D3D12_TEXTURE_BARRIER texture_barrier_d3d12 = {};
		const TextureBarrier &texture_barrier_rd = p_texture_barriers[i];
		TextureInfo *texture_info = (TextureInfo *)(texture_barrier_rd.texture.id);
		if (texture_info->main_texture) {
			texture_info = texture_info->main_texture;
		}
		// Textures created for simultaneous access do not need explicit transitions.
		if (texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) {
			continue;
		}
		_rd_stages_and_access_to_d3d12(p_src_stages, texture_barrier_rd.prev_layout, texture_barrier_rd.src_access, texture_barrier_d3d12.SyncBefore, texture_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, texture_barrier_rd.next_layout, texture_barrier_rd.dst_access, texture_barrier_d3d12.SyncAfter, texture_barrier_d3d12.AccessAfter);
		texture_barrier_d3d12.LayoutBefore = _rd_texture_layout_to_d3d12_barrier_layout(texture_barrier_rd.prev_layout, cmd_buf_info->list_type);
		texture_barrier_d3d12.LayoutAfter = _rd_texture_layout_to_d3d12_barrier_layout(texture_barrier_rd.next_layout, cmd_buf_info->list_type);
		texture_barrier_d3d12.pResource = texture_info->resource;
		const bool covers_all = texture_barrier_rd.subresources.mipmap_count == texture_info->mipmaps && texture_barrier_rd.subresources.layer_count == texture_info->layers;
		if (covers_all) {
			// So, all resources. Then, let's be explicit about it so D3D12 doesn't think
			// we are dealing with a subset of subresources.
			texture_barrier_d3d12.Subresources.IndexOrFirstMipLevel = 0xffffffff;
			texture_barrier_d3d12.Subresources.NumMipLevels = 0;
			// Because NumMipLevels == 0, all the other fields are ignored by D3D12.
		} else {
			texture_barrier_d3d12.Subresources.IndexOrFirstMipLevel = texture_barrier_rd.subresources.base_mipmap;
			texture_barrier_d3d12.Subresources.NumMipLevels = texture_barrier_rd.subresources.mipmap_count;
			texture_barrier_d3d12.Subresources.FirstArraySlice = texture_barrier_rd.subresources.base_layer;
			texture_barrier_d3d12.Subresources.NumArraySlices = texture_barrier_rd.subresources.layer_count;
			texture_barrier_d3d12.Subresources.FirstPlane = _compute_plane_slice(texture_info->format, texture_barrier_rd.subresources.aspect);
			texture_barrier_d3d12.Subresources.NumPlanes = format_get_plane_count(texture_info->format);
		}
		texture_barrier_d3d12.Flags = (texture_barrier_rd.prev_layout == RDD::TEXTURE_LAYOUT_UNDEFINED) ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD : D3D12_TEXTURE_BARRIER_FLAG_NONE;
		texture_barriers.push_back(texture_barrier_d3d12);

		// GodotNext: pu_dlss_d3d12 (#119). Keep per-subresource enhanced layouts current for driver callbacks.
		ResourceInfo::States *res_states = texture_info->states_ptr;
		if (res_states != nullptr && !res_states->subresource_layouts.is_empty()) {
			if (covers_all) {
				for (uint32_t s = 0; s < res_states->subresource_layouts.size(); s++) {
					res_states->subresource_layouts[s] = texture_barrier_d3d12.LayoutAfter;
				}
			} else {
				for (uint32_t layer = 0; layer < texture_barrier_rd.subresources.layer_count; layer++) {
					for (uint32_t mip = 0; mip < texture_barrier_rd.subresources.mipmap_count; mip++) {
						const uint32_t subresource = D3D12CalcSubresource(
								texture_barrier_rd.subresources.base_mipmap + mip,
								texture_barrier_rd.subresources.base_layer + layer,
								0,
								texture_info->desc.MipLevels,
								texture_info->desc.ArraySize());
						if (subresource < res_states->subresource_layouts.size()) {
							res_states->subresource_layouts[subresource] = texture_barrier_d3d12.LayoutAfter;
						}
					}
				}
			}
		}
	}

	// Define the barrier groups and execute.

	D3D12_BARRIER_GROUP barrier_groups[3] = {};
	uint32_t barrier_groups_count = 0;

	if (!global_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_GLOBAL;
		barrier_group.NumBarriers = global_barriers.size();
		barrier_group.pGlobalBarriers = global_barriers.ptr();
	}

	if (!buffer_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_BUFFER;
		barrier_group.NumBarriers = buffer_barriers.size();
		barrier_group.pBufferBarriers = buffer_barriers.ptr();
	}

	if (!texture_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_TEXTURE;
		barrier_group.NumBarriers = texture_barriers.size();
		barrier_group.pTextureBarriers = texture_barriers.ptr();
	}

	if (barrier_groups_count) {
		cmd_buf_info->cmd_list_7->Barrier(barrier_groups_count, barrier_groups);
	}
}

// GodotNext: pu_dlss_d3d12 (#119). Compatible barrier access bits for each tracked enhanced layout.
static D3D12_BARRIER_ACCESS _d3d12_barrier_layout_access(D3D12_BARRIER_LAYOUT p_layout, D3D12_COMMAND_LIST_TYPE p_list_type) {
	switch (p_layout) {
		case D3D12_BARRIER_LAYOUT_UNDEFINED:
			return D3D12_BARRIER_ACCESS_NO_ACCESS;
		case D3D12_BARRIER_LAYOUT_COMMON:
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
		case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
			return D3D12_BARRIER_ACCESS_COMMON;
		case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
		case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
			return D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
		case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE:
			return D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
			return (p_list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? D3D12_BARRIER_ACCESS_COMMON : D3D12_BARRIER_ACCESS_RENDER_TARGET;
		case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
			return (p_list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? D3D12_BARRIER_ACCESS_COMMON : (D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE);
		case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
			return (p_list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? D3D12_BARRIER_ACCESS_COMMON : D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE:
			return (p_list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? D3D12_BARRIER_ACCESS_SHADER_RESOURCE : (D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
		case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
		case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE:
			return D3D12_BARRIER_ACCESS_COPY_SOURCE;
		case D3D12_BARRIER_LAYOUT_COPY_DEST:
		case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
		case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
			return D3D12_BARRIER_ACCESS_COPY_DEST;
		case D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE:
			return D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
		case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
			return D3D12_BARRIER_ACCESS_RESOLVE_DEST;
		case D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE:
			return (p_list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? D3D12_BARRIER_ACCESS_COMMON : D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
		default:
			return D3D12_BARRIER_ACCESS_COMMON;
	}
}

void RenderingDeviceDriverD3D12::driver_callback_transition_textures(CommandBufferID p_cmd_buffer, VectorView<TextureID> p_textures, VectorView<bool> p_read_write) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(cmd_buf_info);
	ERR_FAIL_COND(p_textures.size() != p_read_write.size());

	if (p_textures.size() == 0) {
		return;
	}

	// Deduplicate entries covering the same (owner_texture, subresource range); write access wins.
	struct UniqueTextureEntry {
		TextureInfo *tex_info = nullptr;
		TextureInfo *owner_tex = nullptr;
		bool read_write = false;
	};
	LocalVector<UniqueTextureEntry> entries;
	entries.reserve(p_textures.size());
	for (uint32_t i = 0; i < p_textures.size(); i++) {
		if (p_textures[i].id == 0) {
			continue;
		}
		TextureInfo *tex_info = (TextureInfo *)p_textures[i].id;
		TextureInfo *owner_tex = tex_info->main_texture ? tex_info->main_texture : tex_info;
		if (owner_tex->resource == nullptr) {
			continue;
		}
		bool merged = false;
		for (uint32_t j = 0; j < entries.size(); j++) {
			if (entries[j].owner_tex == owner_tex &&
					entries[j].tex_info->base_mip == tex_info->base_mip &&
					entries[j].tex_info->mipmaps == tex_info->mipmaps &&
					entries[j].tex_info->base_layer == tex_info->base_layer &&
					entries[j].tex_info->layers == tex_info->layers) {
				entries[j].read_write = entries[j].read_write || p_read_write[i];
				merged = true;
				break;
			}
		}
		if (!merged) {
			UniqueTextureEntry entry;
			entry.tex_info = tex_info;
			entry.owner_tex = owner_tex;
			entry.read_write = p_read_write[i];
			entries.push_back(entry);
		}
	}

	if (entries.is_empty()) {
		return;
	}

	if (!barrier_capabilities.enhanced_barriers_supported) {
		// Legacy barrier path: drive all subresource transitions through _resource_transition_batch
		// and _resource_transitions_flush so subsequent lazy transitions stay in sync.
		for (uint32_t idx = 0; idx < entries.size(); idx++) {
			TextureInfo *tex_info = entries[idx].tex_info;
			TextureInfo *owner_tex = entries[idx].owner_tex;
			if (owner_tex->states_ptr == nullptr) {
				continue;
			}
			const D3D12_RESOURCE_STATES wanted_state = entries[idx].read_write
					? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
					: D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			uint32_t planes = 1;
			if ((owner_tex->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
				planes = format_get_plane_count(owner_tex->format);
			}
			const uint32_t state_count = owner_tex->states_ptr->subresource_states.size();
			for (uint32_t layer = 0; layer < tex_info->layers; layer++) {
				for (uint32_t mip = 0; mip < tex_info->mipmaps; mip++) {
					const uint32_t subresource = D3D12CalcSubresource(
							tex_info->base_mip + mip,
							tex_info->base_layer + layer,
							0,
							owner_tex->desc.MipLevels,
							owner_tex->desc.ArraySize());
					if (subresource < state_count) {
						_resource_transition_batch(cmd_buf_info, owner_tex, subresource, planes, wanted_state);
					}
				}
			}
		}
		_resource_transitions_flush(cmd_buf_info);
		return;
	}

	// Enhanced barrier path: transition each texture to UNORDERED_ACCESS or DIRECT_QUEUE_SHADER_RESOURCE
	// (or SHADER_RESOURCE on compute lists) and remember its pre-callback layout for restore.
	ERR_FAIL_NULL(cmd_buf_info->cmd_list_7);
	cmd_buf_info->callback_saved_layouts.clear();

	thread_local LocalVector<D3D12_TEXTURE_BARRIER> texture_barriers;
	texture_barriers.clear();

	const D3D12_BARRIER_LAYOUT srv_layout = (cmd_buf_info->list_type == D3D12_COMMAND_LIST_TYPE_DIRECT)
			? D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE
			: D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;

	for (uint32_t idx = 0; idx < entries.size(); idx++) {
		TextureInfo *tex_info = entries[idx].tex_info;
		TextureInfo *owner_tex = entries[idx].owner_tex;
		if ((owner_tex->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) {
			continue;
		}
		ResourceInfo::States *res_states = owner_tex->states_ptr;
		if (res_states == nullptr) {
			continue;
		}

		const bool rw = entries[idx].read_write;
		const D3D12_BARRIER_LAYOUT target_layout = rw ? D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS : srv_layout;
		const D3D12_BARRIER_ACCESS target_access = rw ? D3D12_BARRIER_ACCESS_UNORDERED_ACCESS : D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		const uint32_t planes = (owner_tex->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? format_get_plane_count(owner_tex->format) : 1u;

		const bool covers_all = (tex_info->base_mip == 0 && tex_info->base_layer == 0 &&
				tex_info->mipmaps == static_cast<uint32_t>(owner_tex->desc.MipLevels) &&
				tex_info->layers == static_cast<uint32_t>(owner_tex->desc.ArraySize()));

		bool uniform_layout = true;
		D3D12_BARRIER_LAYOUT common_layout = D3D12_BARRIER_LAYOUT_COMMON;
		bool has_first_layout = false;
		if (!res_states->subresource_layouts.is_empty()) {
			for (uint32_t layer = 0; layer < tex_info->layers && uniform_layout; layer++) {
				for (uint32_t mip = 0; mip < tex_info->mipmaps; mip++) {
					const uint32_t subresource = D3D12CalcSubresource(
							tex_info->base_mip + mip,
							tex_info->base_layer + layer,
							0,
							owner_tex->desc.MipLevels,
							owner_tex->desc.ArraySize());
					const D3D12_BARRIER_LAYOUT sub_layout = (subresource < res_states->subresource_layouts.size())
							? res_states->subresource_layouts[subresource]
							: D3D12_BARRIER_LAYOUT_COMMON;
					if (!has_first_layout) {
						common_layout = sub_layout;
						has_first_layout = true;
					} else if (sub_layout != common_layout) {
						uniform_layout = false;
						break;
					}
				}
			}
		}

		if (covers_all && uniform_layout) {
			if (common_layout != target_layout || rw) {
				D3D12_TEXTURE_BARRIER barrier = {};
				barrier.SyncBefore = (common_layout == D3D12_BARRIER_LAYOUT_UNDEFINED) ? D3D12_BARRIER_SYNC_NONE : D3D12_BARRIER_SYNC_ALL;
				barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
				barrier.AccessBefore = _d3d12_barrier_layout_access(common_layout, cmd_buf_info->list_type);
				barrier.AccessAfter = target_access;
				barrier.LayoutBefore = common_layout;
				barrier.LayoutAfter = target_layout;
				barrier.pResource = owner_tex->resource;
				barrier.Subresources.IndexOrFirstMipLevel = 0xffffffff;
				barrier.Subresources.NumMipLevels = 0;
				barrier.Flags = (common_layout == D3D12_BARRIER_LAYOUT_UNDEFINED) ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD : D3D12_TEXTURE_BARRIER_FLAG_NONE;
				texture_barriers.push_back(barrier);

				CommandBufferInfo::CallbackSavedTextureLayout saved;
				saved.owner_texture = owner_tex;
				saved.base_mip = 0;
				saved.mipmaps = owner_tex->desc.MipLevels;
				saved.base_layer = 0;
				saved.layers = owner_tex->desc.ArraySize();
				saved.planes = planes;
				saved.all_subresources = true;
				saved.saved_layout = common_layout;
				saved.active_layout = target_layout;
				saved.read_write = rw;
				cmd_buf_info->callback_saved_layouts.push_back(saved);

				for (uint32_t s = 0; s < res_states->subresource_layouts.size(); s++) {
					res_states->subresource_layouts[s] = target_layout;
				}
			}
		} else {
			for (uint32_t layer = 0; layer < tex_info->layers; layer++) {
				for (uint32_t mip = 0; mip < tex_info->mipmaps; mip++) {
					const uint32_t abs_mip = tex_info->base_mip + mip;
					const uint32_t abs_layer = tex_info->base_layer + layer;
					const uint32_t subresource = D3D12CalcSubresource(
							abs_mip,
							abs_layer,
							0,
							owner_tex->desc.MipLevels,
							owner_tex->desc.ArraySize());
					const D3D12_BARRIER_LAYOUT cur_layout = (subresource < res_states->subresource_layouts.size())
							? res_states->subresource_layouts[subresource]
							: D3D12_BARRIER_LAYOUT_COMMON;
					if (cur_layout == target_layout && !rw) {
						continue;
					}

					D3D12_TEXTURE_BARRIER barrier = {};
					barrier.SyncBefore = (cur_layout == D3D12_BARRIER_LAYOUT_UNDEFINED) ? D3D12_BARRIER_SYNC_NONE : D3D12_BARRIER_SYNC_ALL;
					barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
					barrier.AccessBefore = _d3d12_barrier_layout_access(cur_layout, cmd_buf_info->list_type);
					barrier.AccessAfter = target_access;
					barrier.LayoutBefore = cur_layout;
					barrier.LayoutAfter = target_layout;
					barrier.pResource = owner_tex->resource;
					barrier.Subresources.IndexOrFirstMipLevel = abs_mip;
					barrier.Subresources.NumMipLevels = 1;
					barrier.Subresources.FirstArraySlice = abs_layer;
					barrier.Subresources.NumArraySlices = 1;
					barrier.Subresources.FirstPlane = 0;
					barrier.Subresources.NumPlanes = planes;
					barrier.Flags = (cur_layout == D3D12_BARRIER_LAYOUT_UNDEFINED) ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD : D3D12_TEXTURE_BARRIER_FLAG_NONE;
					texture_barriers.push_back(barrier);

					CommandBufferInfo::CallbackSavedTextureLayout saved;
					saved.owner_texture = owner_tex;
					saved.base_mip = abs_mip;
					saved.mipmaps = 1;
					saved.base_layer = abs_layer;
					saved.layers = 1;
					saved.planes = planes;
					saved.all_subresources = false;
					saved.saved_layout = cur_layout;
					saved.active_layout = target_layout;
					saved.read_write = rw;
					cmd_buf_info->callback_saved_layouts.push_back(saved);

					if (subresource < res_states->subresource_layouts.size()) {
						res_states->subresource_layouts[subresource] = target_layout;
					}
				}
			}
		}
	}

	if (!texture_barriers.is_empty()) {
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_TEXTURE;
		group.NumBarriers = texture_barriers.size();
		group.pTextureBarriers = texture_barriers.ptr();
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	}
}

void RenderingDeviceDriverD3D12::driver_callback_restore_textures(CommandBufferID p_cmd_buffer, VectorView<TextureID> p_textures, VectorView<bool> p_read_write) {
	(void)p_textures;
	(void)p_read_write;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		return;
	}

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(cmd_buf_info);
	ERR_FAIL_NULL(cmd_buf_info->cmd_list_7);

	if (cmd_buf_info->callback_saved_layouts.is_empty()) {
		return;
	}

	thread_local LocalVector<D3D12_TEXTURE_BARRIER> texture_barriers;
	texture_barriers.clear();

	for (uint32_t i = cmd_buf_info->callback_saved_layouts.size(); i > 0; i--) {
		const CommandBufferInfo::CallbackSavedTextureLayout &saved = cmd_buf_info->callback_saved_layouts[i - 1];
		if (saved.owner_texture == nullptr || saved.owner_texture->resource == nullptr) {
			continue;
		}

		D3D12_BARRIER_LAYOUT restore_layout = saved.saved_layout;
		D3D12_BARRIER_ACCESS restore_access = D3D12_BARRIER_ACCESS_COMMON;
		if (restore_layout == D3D12_BARRIER_LAYOUT_UNDEFINED) {
			// Enhanced barriers never allow UNDEFINED as LayoutAfter; emit a UAV sync barrier for
			// write textures and keep them in active_layout.
			if (!saved.read_write) {
				continue;
			}
			restore_layout = saved.active_layout;
			restore_access = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		} else {
			restore_access = _d3d12_barrier_layout_access(restore_layout, cmd_buf_info->list_type);
		}

		if (restore_layout == saved.active_layout && !saved.read_write) {
			continue;
		}

		D3D12_TEXTURE_BARRIER barrier = {};
		barrier.SyncBefore = D3D12_BARRIER_SYNC_ALL;
		barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
		barrier.AccessBefore = saved.read_write ? D3D12_BARRIER_ACCESS_UNORDERED_ACCESS : D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		barrier.AccessAfter = restore_access;
		barrier.LayoutBefore = saved.active_layout;
		barrier.LayoutAfter = restore_layout;
		barrier.pResource = saved.owner_texture->resource;
		if (saved.all_subresources) {
			barrier.Subresources.IndexOrFirstMipLevel = 0xffffffff;
			barrier.Subresources.NumMipLevels = 0;
		} else {
			barrier.Subresources.IndexOrFirstMipLevel = saved.base_mip;
			barrier.Subresources.NumMipLevels = saved.mipmaps;
			barrier.Subresources.FirstArraySlice = saved.base_layer;
			barrier.Subresources.NumArraySlices = saved.layers;
			barrier.Subresources.FirstPlane = 0;
			barrier.Subresources.NumPlanes = saved.planes;
		}
		barrier.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
		texture_barriers.push_back(barrier);

		ResourceInfo::States *res_states = saved.owner_texture->states_ptr;
		if (res_states != nullptr && !res_states->subresource_layouts.is_empty()) {
			if (saved.all_subresources) {
				for (uint32_t s = 0; s < res_states->subresource_layouts.size(); s++) {
					res_states->subresource_layouts[s] = restore_layout;
				}
			} else {
				for (uint32_t layer = 0; layer < saved.layers; layer++) {
					for (uint32_t mip = 0; mip < saved.mipmaps; mip++) {
						const uint32_t subresource = D3D12CalcSubresource(
								saved.base_mip + mip,
								saved.base_layer + layer,
								0,
								saved.owner_texture->desc.MipLevels,
								saved.owner_texture->desc.ArraySize());
						if (subresource < res_states->subresource_layouts.size()) {
							res_states->subresource_layouts[subresource] = restore_layout;
						}
					}
				}
			}
		}
	}

	if (!texture_barriers.is_empty()) {
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_TEXTURE;
		group.NumBarriers = texture_barriers.size();
		group.pTextureBarriers = texture_barriers.ptr();
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	}

	cmd_buf_info->callback_saved_layouts.clear();
}

/****************/
/**** FENCES ****/
/****************/

RDD::FenceID RenderingDeviceDriverD3D12::fence_create() {
	ComPtr<ID3D12Fence> d3d_fence;
	HRESULT res = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d_fence.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), FenceID());

	HANDLE event_handle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	ERR_FAIL_NULL_V(event_handle, FenceID());

	FenceInfo *fence = memnew(FenceInfo);
	fence->d3d_fence = d3d_fence;
	fence->event_handle = event_handle;
	return FenceID(fence);
}

Error RenderingDeviceDriverD3D12::fence_wait(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)(p_fence.id);
	fence->d3d_fence->SetEventOnCompletion(fence->fence_value, fence->event_handle);
	DWORD res = WaitForSingleObjectEx(fence->event_handle, INFINITE, FALSE);
#ifdef PIX_ENABLED
	PIXNotifyWakeFromFenceSignal(fence->event_handle);
#endif

	// GodotNext: d3d12_dxr (#118), hwrt_safety_net. A removed device completes every fence with
	// UINT64_MAX.
	if (fence->d3d_fence->GetCompletedValue() == UINT64_MAX) {
		_on_device_removed();
	}

	return (res == WAIT_FAILED) ? FAILED : OK;
}

// GodotNext: d3d12_dxr (#118), hwrt_safety_net. Tells RenderingDevice first, so NextGI's HWRT fault
// latch is written before the crash, as the Vulkan driver does on VK_ERROR_DEVICE_LOST.
void RenderingDeviceDriverD3D12::_on_device_removed() {
	const HRESULT reason = device->GetDeviceRemovedReason();
	if (reason == S_OK) {
		return;
	}
	notify_device_lost();
	CRASH_NOW_MSG(vformat("D3D12 device was removed (reason 0x%08ux). This could be due to a driver issue, a hardware issue, or the driver resetting itself because it was unresponsive for too long (TDR).", (uint64_t)reason));
}

void RenderingDeviceDriverD3D12::fence_free(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)(p_fence.id);
	CloseHandle(fence->event_handle);
	memdelete(fence);
}

/********************/
/**** SEMAPHORES ****/
/********************/

RDD::SemaphoreID RenderingDeviceDriverD3D12::semaphore_create() {
	ComPtr<ID3D12Fence> d3d_fence;
	HRESULT res = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d_fence.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), SemaphoreID());

	SemaphoreInfo *semaphore = memnew(SemaphoreInfo);
	semaphore->d3d_fence = d3d_fence;
	return SemaphoreID(semaphore);
}

void RenderingDeviceDriverD3D12::semaphore_free(SemaphoreID p_semaphore) {
	SemaphoreInfo *semaphore = (SemaphoreInfo *)(p_semaphore.id);
	memdelete(semaphore);
}

/******************/
/**** COMMANDS ****/
/******************/

// ----- QUEUE FAMILY -----

RDD::CommandQueueFamilyID RenderingDeviceDriverD3D12::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	// Return the command list type encoded plus one so zero is an invalid value.
	// The only ones that support presenting to a surface are direct queues.
	if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_GRAPHICS_BIT) || (p_surface != 0)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_DIRECT + 1);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_COMPUTE_BIT)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_COMPUTE + 1);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_TRANSFER_BIT)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_COPY + 1);
	} else {
		return CommandQueueFamilyID();
	}
}

// ----- QUEUE -----

RDD::CommandQueueID RenderingDeviceDriverD3D12::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	ComPtr<ID3D12CommandQueue> d3d_queue;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = (D3D12_COMMAND_LIST_TYPE)(p_cmd_queue_family.id - 1);
	HRESULT res = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(d3d_queue.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), CommandQueueID());

	if (p_identify_as_main_queue && D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->set_command_queue(d3d_queue.Get());
	}

	CommandQueueInfo *command_queue = memnew(CommandQueueInfo);
	command_queue->d3d_queue = d3d_queue;
	return CommandQueueID(command_queue);
}

Error RenderingDeviceDriverD3D12::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	for (uint32_t i = 0; i < p_wait_semaphores.size(); i++) {
		const SemaphoreInfo *semaphore = (const SemaphoreInfo *)(p_wait_semaphores[i].id);
		command_queue->d3d_queue->Wait(semaphore->d3d_fence.Get(), semaphore->fence_value);
	}

	if (p_cmd_buffers.size() > 0) {
		thread_local LocalVector<ID3D12CommandList *> command_lists;
		command_lists.resize(p_cmd_buffers.size());
		for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
			const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)(p_cmd_buffers[i].id);
			command_lists[i] = cmd_buf_info->cmd_list.Get();
		}

		command_queue->d3d_queue->ExecuteCommandLists(command_lists.size(), command_lists.ptr());

		for (uint32_t i = 0; i < p_cmd_semaphores.size(); i++) {
			SemaphoreInfo *semaphore = (SemaphoreInfo *)(p_cmd_semaphores[i].id);
			semaphore->fence_value++;
			command_queue->d3d_queue->Signal(semaphore->d3d_fence.Get(), semaphore->fence_value);
		}

		if (p_cmd_fence) {
			FenceInfo *fence = (FenceInfo *)(p_cmd_fence.id);
			fence->fence_value++;
			command_queue->d3d_queue->Signal(fence->d3d_fence.Get(), fence->fence_value);
		}
	}

	HRESULT res;
	bool any_present_failed = false;
	// GodotNext: d3d12_interposer_hook (#120). A module's present callback sees each swap chain
	// immediately before and after Present.
	const bool call_present_hook = D3D12Hooks::has_present_callback();
	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
		if (call_present_hook) {
			D3D12Hooks::call_present_callback(swap_chain->d3d_swap_chain.Get(), frames_drawn, D3D12Hooks::PRESENT_STAGE_BEFORE);
		}
		res = swap_chain->d3d_swap_chain->Present(swap_chain->sync_interval, swap_chain->present_flags);
		if (call_present_hook) {
			D3D12Hooks::call_present_callback(swap_chain->d3d_swap_chain.Get(), frames_drawn, D3D12Hooks::PRESENT_STAGE_AFTER);
		}
		if (!SUCCEEDED(res)) {
			// GodotNext: d3d12_dxr (#118), hwrt_safety_net.
			if (res == DXGI_ERROR_DEVICE_REMOVED || res == DXGI_ERROR_DEVICE_RESET) {
				_on_device_removed();
			}
			print_verbose(vformat("D3D12: Presenting swapchain failed with error 0x%08ux.", (uint64_t)res));
			any_present_failed = true;
		}
	}

	return any_present_failed ? FAILED : OK;
}

void RenderingDeviceDriverD3D12::command_queue_free(CommandQueueID p_cmd_queue) {
	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	memdelete(command_queue);
}

// ----- POOL -----

RDD::CommandPoolID RenderingDeviceDriverD3D12::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	CommandPoolInfo *command_pool = memnew(CommandPoolInfo);
	command_pool->queue_family = p_cmd_queue_family;
	command_pool->buffer_type = p_cmd_buffer_type;
	return CommandPoolID(command_pool);
}

bool RenderingDeviceDriverD3D12::command_pool_reset(CommandPoolID p_cmd_pool) {
	return true;
}

void RenderingDeviceDriverD3D12::command_pool_free(CommandPoolID p_cmd_pool) {
	CommandPoolInfo *command_pool = (CommandPoolInfo *)(p_cmd_pool.id);

	// Destroy all command buffers associated with this command pool, mirroring Vulkan's behavior.
	SelfList<CommandBufferInfo> *cmd_buf_elem = command_pool->command_buffers.first();
	while (cmd_buf_elem != nullptr) {
		CommandBufferInfo *cmd_buf_info = cmd_buf_elem->self();
		cmd_buf_elem = cmd_buf_elem->next();

		cmd_buf_info->cmd_list.Reset();
		cmd_buf_info->cmd_list_1.Reset();
		cmd_buf_info->cmd_list_4.Reset(); // GodotNext: d3d12_dxr (#118)
		cmd_buf_info->cmd_list_5.Reset();
		cmd_buf_info->cmd_list_7.Reset();
		cmd_buf_info->cmd_allocator.Reset();

		resource_descriptor_heap_pool.free(cmd_buf_info->uav_alloc);
		rtv_descriptor_heap_pool.free(cmd_buf_info->rtv_alloc);
		dsv_descriptor_heap_pool.free(cmd_buf_info->dsv_alloc);

		// GodotNext: d3d12_rt_pipelines (#121)
		for (CommandBufferInfo::DispatchRaysArguments &chunk : cmd_buf_info->dispatch_rays_arguments) {
			buffer_unmap(chunk.upload);
			buffer_free(chunk.upload);
			buffer_free(chunk.arguments);
		}
		cmd_buf_info->dispatch_rays_arguments.clear();

		VersatileResource::free(resources_allocator, cmd_buf_info);
	}

	memdelete(command_pool);
}

// ----- BUFFER -----

RDD::CommandBufferID RenderingDeviceDriverD3D12::command_buffer_create(CommandPoolID p_cmd_pool) {
	DEV_ASSERT(p_cmd_pool);

	CommandPoolInfo *command_pool = (CommandPoolInfo *)(p_cmd_pool.id);
	D3D12_COMMAND_LIST_TYPE list_type;
	if (command_pool->buffer_type == COMMAND_BUFFER_TYPE_SECONDARY) {
		list_type = D3D12_COMMAND_LIST_TYPE_BUNDLE;
	} else {
		list_type = D3D12_COMMAND_LIST_TYPE(command_pool->queue_family.id - 1);
	}

	ComPtr<ID3D12CommandAllocator> cmd_allocator;
	{
		HRESULT res = device->CreateCommandAllocator(list_type, IID_PPV_ARGS(cmd_allocator.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), CommandBufferID(), "CreateCommandAllocator failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	ComPtr<ID3D12GraphicsCommandList> cmd_list;
	{
		HRESULT res = device->CreateCommandList(0, list_type, cmd_allocator.Get(), nullptr, IID_PPV_ARGS(cmd_list.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), CommandBufferID(), "CreateCommandList failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		cmd_list->Close();
	}

	CPUDescriptorHeapPool::Allocation uav_alloc;
	CPUDescriptorHeapPool::Allocation rtv_alloc;
	CPUDescriptorHeapPool::Allocation dsv_alloc;

	if (list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		Error err = resource_descriptor_heap_pool.allocate(1, device.Get(), uav_alloc);
		ERR_FAIL_COND_V(err != OK, CommandBufferID());

		err = rtv_descriptor_heap_pool.allocate(1, device.Get(), rtv_alloc);
		if (unlikely(err != OK)) {
			resource_descriptor_heap_pool.free(uav_alloc);
			ERR_FAIL_V(CommandBufferID());
		}

		err = dsv_descriptor_heap_pool.allocate(1, device.Get(), dsv_alloc);
		if (unlikely(err != OK)) {
			resource_descriptor_heap_pool.free(uav_alloc);
			rtv_descriptor_heap_pool.free(rtv_alloc);
			ERR_FAIL_V(CommandBufferID());
		}
	}

	// Bookkeep

	CommandBufferInfo *cmd_buf_info = VersatileResource::allocate<CommandBufferInfo>(resources_allocator);
	cmd_buf_info->list_type = list_type;
	cmd_buf_info->cmd_allocator = cmd_allocator;
	cmd_buf_info->cmd_list = cmd_list;

	cmd_list->QueryInterface(cmd_buf_info->cmd_list_1.GetAddressOf());
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_4.GetAddressOf()); // GodotNext: d3d12_dxr (#118)
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_5.GetAddressOf());
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_6.GetAddressOf()); // GodotNext: rd_mesh_shaders (#178)
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_7.GetAddressOf());

	cmd_buf_info->uav_alloc = uav_alloc;
	cmd_buf_info->rtv_alloc = rtv_alloc;
	cmd_buf_info->dsv_alloc = dsv_alloc;

	// Add this command buffer to the command pool's list of command buffers.
	command_pool->command_buffers.add(&cmd_buf_info->command_buffer_info_elem);

	return CommandBufferID(cmd_buf_info);
}

bool RenderingDeviceDriverD3D12::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	HRESULT res = cmd_buf_info->cmd_allocator->Reset();
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	res = cmd_buf_info->cmd_list->Reset(cmd_buf_info->cmd_allocator.Get(), nullptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return true;
}

bool RenderingDeviceDriverD3D12::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	HRESULT res = cmd_buf_info->cmd_allocator->Reset();
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	res = cmd_buf_info->cmd_list->Reset(cmd_buf_info->cmd_allocator.Get(), nullptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return true;
}

void RenderingDeviceDriverD3D12::command_buffer_end(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	HRESULT res = cmd_buf_info->cmd_list->Close();

	ERR_FAIL_COND_MSG(!SUCCEEDED(res), "Close failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->graphics_root_signature_crc = 0;
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->compute_root_signature_crc = 0;
	cmd_buf_info->pending_dyn_params = true;
	cmd_buf_info->descriptor_heaps_set = false;
	cmd_buf_info->callback_saved_layouts.clear();
	// GodotNext: d3d12_rt_pipelines (#121). The next recording starts after this one ran, so it reuses the indirect
	// trace arguments from the first slot, and nothing has accessed them yet in it.
	cmd_buf_info->dispatch_rays_arguments_used = 0;
	for (CommandBufferInfo::DispatchRaysArguments &chunk : cmd_buf_info->dispatch_rays_arguments) {
		chunk.accessed = false;
	}
}

void RenderingDeviceDriverD3D12::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	for (uint32_t i = 0; i < p_secondary_cmd_buffers.size(); i++) {
		const CommandBufferInfo *secondary_cb_info = (const CommandBufferInfo *)p_secondary_cmd_buffers[i].id;
		cmd_buf_info->cmd_list->ExecuteBundle(secondary_cb_info->cmd_list.Get());
	}
}

/********************/
/**** SWAP CHAIN ****/
/********************/

void RenderingDeviceDriverD3D12::_swap_chain_release(SwapChain *p_swap_chain) {
	_swap_chain_release_buffers(p_swap_chain);

	if (p_swap_chain->render_pass.id != 0) {
		render_pass_free(p_swap_chain->render_pass);
		p_swap_chain->render_pass = RenderPassID();
	}

	p_swap_chain->d3d_swap_chain.Reset();
}

void RenderingDeviceDriverD3D12::_swap_chain_release_buffers(SwapChain *p_swap_chain) {
	for (ID3D12Resource *render_target : p_swap_chain->render_targets) {
		render_target->Release();
	}

	p_swap_chain->render_targets.clear();
	p_swap_chain->render_targets_info.clear();

	for (RDD::FramebufferID framebuffer : p_swap_chain->framebuffers) {
		framebuffer_free(framebuffer);
	}

	p_swap_chain->framebuffers.clear();
}

RDD::RenderPassID RenderingDeviceDriverD3D12::_swap_chain_create_render_pass(RDD::DataFormat p_format) {
	// Create the render pass that will be used to draw to the swap chain's framebuffers.
	RDD::Attachment attachment;
	attachment.format = p_format;
	attachment.samples = RDD::TEXTURE_SAMPLES_1;
	attachment.load_op = RDD::ATTACHMENT_LOAD_OP_CLEAR;
	attachment.store_op = RDD::ATTACHMENT_STORE_OP_STORE;

	RDD::Subpass subpass;
	RDD::AttachmentReference color_ref;
	color_ref.attachment = 0;
	color_ref.aspect.set_flag(RDD::TEXTURE_ASPECT_COLOR_BIT);
	subpass.color_references.push_back(color_ref);

	return render_pass_create(attachment, subpass, {}, 1, AttachmentReference());
}

void RenderingDeviceDriverD3D12::_determine_swap_chain_format(SwapChain *p_swap_chain, DataFormat &r_format, ColorSpace &r_color_space) {
	DEV_ASSERT(p_swap_chain);
	DEV_ASSERT(p_swap_chain->surface != 0);

	// Direct3D Hardware level 10 mandates support for all these formats.
	// Godot requires at least Hardware level 11, so these formats are guaranteed to be supported.
	if (context_driver->surface_get_hdr_output_enabled(p_swap_chain->surface)) {
		r_format = DATA_FORMAT_R16G16B16A16_SFLOAT;
		r_color_space = COLOR_SPACE_REC709_LINEAR;
	} else {
		r_format = DATA_FORMAT_R8G8B8A8_UNORM;
		r_color_space = COLOR_SPACE_REC709_NONLINEAR_SRGB;
	}
}

RDD::SwapChainID RenderingDeviceDriverD3D12::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	DEV_ASSERT(p_surface != 0);

	// Create an empty swap chain until it is resized.
	SwapChain *swap_chain = memnew(SwapChain);
	swap_chain->surface = p_surface;
	return SwapChainID(swap_chain);
}

Error RenderingDeviceDriverD3D12::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	DEV_ASSERT(p_cmd_queue.id != 0);
	DEV_ASSERT(p_swap_chain.id != 0);

	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	RenderingContextDriverD3D12::Surface *surface = (RenderingContextDriverD3D12::Surface *)(swap_chain->surface);
	if (surface->width == 0 || surface->height == 0) {
		// Very likely the window is minimized, don't create a swap chain.
		return ERR_SKIP;
	}

	HRESULT res;
	const bool is_tearing_supported = context_driver->get_tearing_supported();
	UINT sync_interval = 0;
	UINT present_flags = 0;
	UINT creation_flags = 0;
	switch (surface->vsync_mode) {
		case DisplayServerEnums::VSYNC_MAILBOX: {
			sync_interval = 1;
			present_flags = DXGI_PRESENT_RESTART;
		} break;
		case DisplayServerEnums::VSYNC_ENABLED: {
			sync_interval = 1;
			present_flags = 0;
		} break;
		case DisplayServerEnums::VSYNC_DISABLED: {
			sync_interval = 0;
			present_flags = is_tearing_supported ? DXGI_PRESENT_ALLOW_TEARING : 0;
			creation_flags = is_tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		} break;
		case DisplayServerEnums::VSYNC_ADAPTIVE: // Unsupported.
		default:
			sync_interval = 1;
			present_flags = 0;
			break;
	}

	RDD::DataFormat new_data_format;
	RDD::ColorSpace new_color_space;
	_determine_swap_chain_format(swap_chain, new_data_format, new_color_space);

	if (swap_chain->d3d_swap_chain != nullptr && (creation_flags != swap_chain->creation_flags || new_data_format != swap_chain->data_format)) {
		// The swap chain must be recreated if the creation flags or data format are different.
		_swap_chain_release(swap_chain);
	}

	swap_chain->data_format = new_data_format;

#ifdef DCOMP_ENABLED
	bool create_for_composition = OS::get_singleton()->is_layered_allowed();
#else
	if (OS::get_singleton()->is_layered_allowed()) {
		WARN_PRINT_ONCE("Window transparency is not supported without DirectComposition on D3D12.");
	}
	bool create_for_composition = false;
#endif

	DXGI_SWAP_CHAIN_DESC1 swap_chain_desc = {};
	if (swap_chain->d3d_swap_chain != nullptr) {
		_swap_chain_release_buffers(swap_chain);
		res = swap_chain->d3d_swap_chain->ResizeBuffers(p_desired_framebuffer_count, surface->width, surface->height, DXGI_FORMAT_UNKNOWN, creation_flags);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_UNAVAILABLE);
	} else {
		DEV_ASSERT(swap_chain->render_pass.id == 0);
		swap_chain->render_pass = _swap_chain_create_render_pass(new_data_format);
		ERR_FAIL_COND_V(!swap_chain->render_pass, ERR_CANT_CREATE);

		swap_chain_desc.BufferCount = p_desired_framebuffer_count;
		swap_chain_desc.Format = RD_TO_D3D12_FORMAT[swap_chain->data_format].general_format;
		swap_chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		swap_chain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		swap_chain_desc.SampleDesc.Count = 1;
		swap_chain_desc.Flags = creation_flags;
		swap_chain_desc.Scaling = DXGI_SCALING_STRETCH;
		if (create_for_composition) {
			swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
			has_comp_alpha[(uint64_t)p_cmd_queue.id] = true;
		} else {
			swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
			has_comp_alpha[(uint64_t)p_cmd_queue.id] = false;
		}
		swap_chain_desc.Width = surface->width;
		swap_chain_desc.Height = surface->height;

		ComPtr<IDXGISwapChain1> swap_chain_1;
		if (create_for_composition) {
			res = context_driver->dxgi_factory_get()->CreateSwapChainForComposition(command_queue->d3d_queue.Get(), &swap_chain_desc, nullptr, swap_chain_1.GetAddressOf());
			if (!SUCCEEDED(res)) {
				WARN_PRINT_ONCE("Window transparency is not supported without DirectComposition on D3D12.");
				swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
				has_comp_alpha[(uint64_t)p_cmd_queue.id] = false;
				create_for_composition = false;

				res = context_driver->dxgi_factory_get()->CreateSwapChainForHwnd(command_queue->d3d_queue.Get(), surface->hwnd, &swap_chain_desc, nullptr, nullptr, swap_chain_1.GetAddressOf());
			}
		} else {
			res = context_driver->dxgi_factory_get()->CreateSwapChainForHwnd(command_queue->d3d_queue.Get(), surface->hwnd, &swap_chain_desc, nullptr, nullptr, swap_chain_1.GetAddressOf());
		}

		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

		swap_chain_1.As(&swap_chain->d3d_swap_chain);
		ERR_FAIL_NULL_V(swap_chain->d3d_swap_chain, ERR_CANT_CREATE);

		res = context_driver->dxgi_factory_get()->MakeWindowAssociation(surface->hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	}

	if (swap_chain->color_space != new_color_space) {
		res = swap_chain->d3d_swap_chain->SetColorSpace1(RD_TO_DXGI_COLOR_SPACE_TYPE[new_color_space]);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

		swap_chain->color_space = new_color_space;
	}

#ifdef DCOMP_ENABLED
	if (create_for_composition) {
		if (surface->composition_device.Get() == nullptr) {
			using PFN_DCompositionCreateDevice = HRESULT(WINAPI *)(IDXGIDevice *, REFIID, void **);
			PFN_DCompositionCreateDevice pfn_DCompositionCreateDevice = (PFN_DCompositionCreateDevice)(void *)GetProcAddress(context_driver->lib_dcomp, "DCompositionCreateDevice");
			ERR_FAIL_NULL_V(pfn_DCompositionCreateDevice, ERR_CANT_CREATE);

			res = pfn_DCompositionCreateDevice(nullptr, IID_PPV_ARGS(surface->composition_device.GetAddressOf()));
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->CreateTargetForHwnd(surface->hwnd, TRUE, surface->composition_target.GetAddressOf());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->CreateVisual(surface->composition_visual.GetAddressOf());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_visual->SetContent(swap_chain->d3d_swap_chain.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_target->SetRoot(surface->composition_visual.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->Commit();
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		} else {
			res = surface->composition_visual->SetContent(swap_chain->d3d_swap_chain.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->Commit();
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		}
	}
#endif

	res = swap_chain->d3d_swap_chain->GetDesc1(&swap_chain_desc);
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	ERR_FAIL_COND_V(swap_chain_desc.BufferCount == 0, ERR_CANT_CREATE);

	surface->width = swap_chain_desc.Width;
	surface->height = swap_chain_desc.Height;

	swap_chain->creation_flags = creation_flags;
	swap_chain->sync_interval = sync_interval;
	swap_chain->present_flags = present_flags;

	// Retrieve the render targets associated to the swap chain and recreate the framebuffers. The following code
	// relies on the address of the elements remaining static when new elements are inserted, so the container must
	// follow this restriction when reserving the right amount of elements beforehand.
	swap_chain->render_targets.reserve(swap_chain_desc.BufferCount);
	swap_chain->render_targets_info.reserve(swap_chain_desc.BufferCount);
	swap_chain->framebuffers.reserve(swap_chain_desc.BufferCount);

	for (uint32_t i = 0; i < swap_chain_desc.BufferCount; i++) {
		// Retrieve the resource corresponding to the swap chain's buffer.
		ID3D12Resource *render_target = nullptr;
		res = swap_chain->d3d_swap_chain->GetBuffer(i, IID_PPV_ARGS(&render_target));
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		swap_chain->render_targets.push_back(render_target);

		// Create texture information for the framebuffer to reference the resource. Since the states pointer must
		// reference an address of the element itself, we must insert it first and then modify it.
		swap_chain->render_targets_info.push_back(TextureInfo());
		TextureInfo &texture_info = swap_chain->render_targets_info[i];
		texture_info.owner_info.states.subresource_states.push_back(D3D12_RESOURCE_STATE_PRESENT);
		texture_info.owner_info.states.subresource_layouts.push_back(D3D12_BARRIER_LAYOUT_PRESENT);
		texture_info.states_ptr = &texture_info.owner_info.states;
		texture_info.format = swap_chain->data_format;
#if defined(_MSC_VER) || !defined(_WIN32)
		texture_info.desc = CD3DX12_RESOURCE_DESC(render_target->GetDesc());
#else
		render_target->GetDesc(&texture_info.desc);
#endif
		texture_info.layers = 1;
		texture_info.mipmaps = 1;
		texture_info.resource = render_target;
		texture_info.view_descs.srv.Format = texture_info.desc.Format;
		texture_info.view_descs.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;

		// Create the framebuffer for this buffer.
		FramebufferID framebuffer = _framebuffer_create(swap_chain->render_pass, TextureID(&swap_chain->render_targets_info[i]), swap_chain_desc.Width, swap_chain_desc.Height, true);
		ERR_FAIL_COND_V(!framebuffer, ERR_CANT_CREATE);
		swap_chain->framebuffers.push_back(framebuffer);
	}

	// Once everything's been created correctly, indicate the surface no longer needs to be resized.
	context_driver->surface_set_needs_resize(swap_chain->surface, false);

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverD3D12::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	DEV_ASSERT(p_swap_chain.id != 0);

	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	if (context_driver->surface_get_needs_resize(swap_chain->surface)) {
		r_resize_required = true;
		return FramebufferID();
	}

	const uint32_t buffer_index = swap_chain->d3d_swap_chain->GetCurrentBackBufferIndex();
	DEV_ASSERT(buffer_index < swap_chain->framebuffers.size());
	return swap_chain->framebuffers[buffer_index];
}

RDD::RenderPassID RenderingDeviceDriverD3D12::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->render_pass;
}

RDD::DataFormat RenderingDeviceDriverD3D12::swap_chain_get_format(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->data_format;
}

RDD::ColorSpace RenderingDeviceDriverD3D12::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->color_space;
}

bool RenderingDeviceDriverD3D12::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	// Our minimum supported version of D3D12 requires support for our HDR colorspaces.
	return true;
}

void RenderingDeviceDriverD3D12::swap_chain_free(SwapChainID p_swap_chain) {
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	_swap_chain_release(swap_chain);
	memdelete(swap_chain);
}

/*********************/
/**** FRAMEBUFFER ****/
/*********************/

D3D12_RENDER_TARGET_VIEW_DESC RenderingDeviceDriverD3D12::_make_rtv_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases) {
	D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {};
	rtv_desc.Format = p_texture_info->view_descs.srv.Format;

	switch (p_texture_info->view_descs.srv.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE1D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
			rtv_desc.Texture1D.MipSlice = p_texture_info->base_mip + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
			rtv_desc.Texture1DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture1DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture1DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture1DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			rtv_desc.Texture2D.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2D.PlaneSlice = p_texture_info->view_descs.srv.Texture2D.PlaneSlice;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			rtv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DArray.ArraySize : p_layers;
			rtv_desc.Texture2DArray.PlaneSlice = p_texture_info->view_descs.srv.Texture2DArray.PlaneSlice;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
			rtv_desc.Texture2DMSArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DMSArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DMSArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE3D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
			rtv_desc.Texture3D.MipSlice = p_texture_info->view_descs.srv.Texture3D.MostDetailedMip + p_mipmap_offset;
			rtv_desc.Texture3D.FirstWSlice = 0;
			rtv_desc.Texture3D.WSize = -1;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE:
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			rtv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->layers : p_layers;
			rtv_desc.Texture2DArray.PlaneSlice = 0;
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}

	return rtv_desc;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC RenderingDeviceDriverD3D12::_make_ranged_uav_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases) {
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = p_texture_info->view_descs.uav;

	uint32_t mip = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
	switch (p_texture_info->view_descs.uav.ViewDimension) {
		case D3D12_UAV_DIMENSION_TEXTURE1D: {
			uav_desc.Texture1DArray.MipSlice = mip;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
			uav_desc.Texture1DArray.MipSlice = mip;
			uav_desc.Texture1DArray.FirstArraySlice = mip;
			uav_desc.Texture1DArray.ArraySize = p_layers;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE2D: {
			uav_desc.Texture2D.MipSlice = mip;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
			uav_desc.Texture2DArray.MipSlice = mip;
			uav_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			uav_desc.Texture2DArray.ArraySize = p_layers;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE3D: {
			uav_desc.Texture3D.MipSlice = mip;
			uav_desc.Texture3D.WSize = MAX(uav_desc.Texture3D.WSize >> p_mipmap_offset, 1U);
		} break;
		default:
			break;
	}

	return uav_desc;
}

// GodotNext: rd_readonly_depth (#301).
D3D12_DEPTH_STENCIL_VIEW_DESC RenderingDeviceDriverD3D12::_make_dsv_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases, D3D12_DSV_FLAGS p_dsv_flags) {
	D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {};
	dsv_desc.Format = RD_TO_D3D12_FORMAT[p_texture_info->format].dsv_format;
	dsv_desc.Flags = p_dsv_flags;

	switch (p_texture_info->view_descs.srv.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE1D: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
			dsv_desc.Texture1D.MipSlice = p_texture_info->base_mip + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			dsv_desc.Texture1DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture1DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture1DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture1DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2D: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			dsv_desc.Texture2D.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
			dsv_desc.Texture2DMS.UnusedField_NothingToDefine = p_texture_info->view_descs.srv.Texture2DMS.UnusedField_NothingToDefine;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
			dsv_desc.Texture2DMSArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DMSArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DMSArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? 6 : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? (p_texture_info->view_descs.srv.TextureCubeArray.NumCubes * 6) : p_layers;
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}

	return dsv_desc;
}

RDD::FramebufferID RenderingDeviceDriverD3D12::_framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height, bool p_is_screen) {
	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;

	uint32_t num_color = 0;
	uint32_t num_depth_stencil = 0;
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *tex_info = (const TextureInfo *)p_attachments[i].id;
		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			num_color++;
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			num_depth_stencil++;
		}
	}

	uint32_t vrs_index = UINT32_MAX;
	for (const Subpass &E : pass_info->subpasses) {
		if (E.fragment_shading_rate_reference.attachment != AttachmentReference::UNUSED) {
			vrs_index = E.fragment_shading_rate_reference.attachment;
		}
	}

	CPUDescriptorHeapPool::Allocation rtv_alloc;
	if (num_color) {
		Error err = rtv_descriptor_heap_pool.allocate(num_color, device.Get(), rtv_alloc);
		ERR_FAIL_COND_V(err != OK, FramebufferID());
	}

	CPUDescriptorHeapPool::Allocation dsv_alloc;
	if (num_depth_stencil) {
		Error err = dsv_descriptor_heap_pool.allocate(num_depth_stencil, device.Get(), dsv_alloc);
		if (unlikely(err != OK)) {
			rtv_descriptor_heap_pool.free(rtv_alloc);
			ERR_FAIL_V(FramebufferID());
		}
	}

	// Bookkeep.
	FramebufferInfo *fb_info = VersatileResource::allocate<FramebufferInfo>(resources_allocator);
	fb_info->is_screen = p_is_screen;

	fb_info->rtv_alloc = rtv_alloc;
	fb_info->dsv_alloc = dsv_alloc;

	fb_info->attachments_handle_inds.resize(p_attachments.size());
	fb_info->attachments.reserve(num_color + num_depth_stencil);

	uint32_t color_idx = 0;
	uint32_t depth_stencil_idx = 0;
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *tex_info = (const TextureInfo *)p_attachments[i].id;

		if (fb_info->size.x == 0) {
			fb_info->size = Size2i(tex_info->desc.Width, tex_info->desc.Height);
		}

		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = _make_rtv_for_texture(tex_info, 0, 0, UINT32_MAX);
			device->CreateRenderTargetView(tex_info->resource, &rtv_desc, get_cpu_handle(fb_info->rtv_alloc.cpu_handle, color_idx, rtv_descriptor_heap_pool.increment_size));

			fb_info->attachments_handle_inds[i] = color_idx;
			fb_info->attachments.push_back(p_attachments[i]);
			color_idx++;
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			// GodotNext: rd_readonly_depth (#301). A read-only depth-stencil render pass requires a
			// read-only DSV so D3D12 allows concurrent SRV reads in the shared layout; only set
			// READ_ONLY_STENCIL when the format actually has a stencil plane.
			D3D12_DSV_FLAGS dsv_flags = D3D12_DSV_FLAG_NONE;
			if (i < pass_info->attachments.size() && pass_info->attachments[i].initial_layout == TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
				dsv_flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
				if (format_get_plane_count(tex_info->format) > 1) {
					dsv_flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
				}
				fb_info->depth_read_only = true;
			}
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = _make_dsv_for_texture(tex_info, 0, 0, UINT32_MAX, true, dsv_flags);
			device->CreateDepthStencilView(tex_info->resource, &dsv_desc, get_cpu_handle(fb_info->dsv_alloc.cpu_handle, depth_stencil_idx, dsv_descriptor_heap_pool.increment_size));

			fb_info->attachments_handle_inds[i] = depth_stencil_idx;
			fb_info->attachments.push_back(p_attachments[i]);
			depth_stencil_idx++;
		} else if (i == vrs_index) {
			fb_info->vrs_attachment = p_attachments[i];
		} else {
			DEV_ASSERT(false);
		}
	}

	DEV_ASSERT(fb_info->attachments.size() == color_idx + depth_stencil_idx);
	DEV_ASSERT((fb_info->vrs_attachment.id != 0) == (vrs_index != UINT32_MAX));

	return FramebufferID(fb_info);
}

RDD::FramebufferID RenderingDeviceDriverD3D12::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	return _framebuffer_create(p_render_pass, p_attachments, p_width, p_height, false);
}

void RenderingDeviceDriverD3D12::framebuffer_free(FramebufferID p_framebuffer) {
	FramebufferInfo *fb_info = (FramebufferInfo *)p_framebuffer.id;

	rtv_descriptor_heap_pool.free(fb_info->rtv_alloc);
	dsv_descriptor_heap_pool.free(fb_info->dsv_alloc);

	VersatileResource::free(resources_allocator, fb_info);
}

/****************/
/**** SHADER ****/
/****************/

bool RenderingDeviceDriverD3D12::_shader_apply_specialization_constants(
		const ShaderInfo *p_shader_info,
		VectorView<PipelineSpecializationConstant> p_specialization_constants,
		HashMap<ShaderStage, Vector<uint8_t>> &r_final_stages_bytecode) {
	// If something needs to be patched, COW will do the trick.
	r_final_stages_bytecode = p_shader_info->stages_bytecode;
	uint32_t stages_re_sign_mask = 0;
	for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
		const PipelineSpecializationConstant &psc = p_specialization_constants[i];
		if (!(p_shader_info->spirv_specialization_constants_ids_mask & (1 << psc.constant_id))) {
			// This SC wasn't even in the original SPIR-V shader.
			continue;
		}
		for (const ShaderInfo::SpecializationConstant &sc : p_shader_info->specialization_constants) {
			if (psc.constant_id == sc.constant_id) {
				if (psc.int_value != sc.int_value) {
					stages_re_sign_mask |= RenderingDXIL::patch_specialization_constant(psc.type, &psc.int_value, sc.stages_bit_offsets, r_final_stages_bytecode, false);
				}
				break;
			}
		}
	}
	// Re-sign patched stages.
	for (KeyValue<ShaderStage, Vector<uint8_t>> &E : r_final_stages_bytecode) {
		ShaderStage stage = E.key;
		if ((stages_re_sign_mask & (1 << stage))) {
			Vector<uint8_t> &bytecode = E.value;
			RenderingDXIL::sign_bytecode(stage, bytecode);
		}
	}

	return true;
}

RDD::ShaderID RenderingDeviceDriverD3D12::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	ShaderInfo shader_info_in;
	const RenderingShaderContainerD3D12 *shader_container_d3d12 = Object::cast_to<RenderingShaderContainerD3D12>(p_shader_container.ptr());
	ERR_FAIL_NULL_V_MSG(shader_container_d3d12, ShaderID(), "Shader container is not a recognized format.");

	RenderingShaderContainerD3D12::ShaderReflectionD3D12 shader_refl_d3d12 = shader_container_d3d12->get_shader_reflection_d3d12();
	// GodotNext: d3d12_rt_pipelines (#121). Also the push constants of a ray-tracing shader whose stages do not read them.
	if (RenderingShaderContainerD3D12::has_root_constants(shader_refl.pipeline_type, shader_refl.push_constant_size, shader_refl_d3d12.dxil_push_constant_stages)) {
		shader_info_in.dxil_push_constant_size = shader_refl.push_constant_size;
	}

	shader_info_in.spirv_specialization_constants_ids_mask = shader_refl_d3d12.spirv_specialization_constants_ids_mask;
	shader_info_in.nir_runtime_data_root_param_idx = shader_refl_d3d12.nir_runtime_data_root_param_idx;
	shader_info_in.pipeline_type = shader_refl.pipeline_type;

	shader_info_in.sets.resize(shader_refl.uniform_sets.size());
	for (uint32_t i = 0; i < shader_info_in.sets.size(); i++) {
		const RenderingShaderContainerD3D12::ReflectionBindingSetDataD3D12 &set_d3d12 = shader_refl_d3d12.reflection_binding_sets_d3d12[i];

		ShaderInfo::UniformSet &set = shader_info_in.sets[i];
		set.resource_root_param_idx = set_d3d12.resource_root_param_idx;
		set.resource_descriptor_count = set_d3d12.resource_descriptor_count;
		set.sampler_root_param_idx = set_d3d12.sampler_root_param_idx;
		set.sampler_descriptor_count = set_d3d12.sampler_descriptor_count;

		set.bindings.resize(shader_refl.uniform_sets[i].size());
		for (uint32_t j = 0; j < set.bindings.size(); j++) {
			const ShaderUniform &uniform = shader_refl.uniform_sets[i][j];
			const RenderingShaderContainerD3D12::ReflectionBindingDataD3D12 &uniform_d3d12 = shader_refl_d3d12.reflection_binding_set_uniforms_d3d12[i][j];
			ShaderInfo::UniformBindingInfo &binding = set.bindings[j];
			binding.stages = uniform_d3d12.dxil_stages;
			// GodotNext: d3d12_rt_pipelines (#121). A ray-tracing set binds for every stage of the pipeline, which
			// includes stages of other shaders, so the legacy barrier path prepares every binding the shader declares.
			if (shader_refl.pipeline_type == PIPELINE_TYPE_RAYTRACING) {
				binding.stages |= uint32_t(uniform.stages);
			}
			binding.res_class = (ResourceClass)(uniform_d3d12.resource_class);
			binding.type = UniformType(uniform.type);
			binding.length = uniform.length;
			binding.writable = uniform.writable;
			binding.resource_descriptor_offset = uniform_d3d12.resource_descriptor_offset;
			binding.sampler_descriptor_offset = uniform_d3d12.sampler_descriptor_offset;
			binding.root_param_idx = uniform_d3d12.root_param_idx;
		}
	}

	shader_info_in.specialization_constants.resize(shader_refl.specialization_constants.size());
	for (uint32_t i = 0; i < shader_info_in.specialization_constants.size(); i++) {
		ShaderInfo::SpecializationConstant &sc = shader_info_in.specialization_constants[i];
		const ShaderSpecializationConstant &src_sc = shader_refl.specialization_constants[i];
		const RenderingShaderContainerD3D12::ReflectionSpecializationDataD3D12 &src_sc_d3d12 = shader_refl_d3d12.reflection_specialization_data_d3d12[i];
		sc.constant_id = src_sc.constant_id;
		sc.int_value = src_sc.int_value;
		memcpy(sc.stages_bit_offsets, src_sc_d3d12.stages_bit_offsets, sizeof(sc.stages_bit_offsets));
	}

	Vector<uint8_t> decompressed_code;
	for (uint32_t i = 0; i < shader_refl.stages_vector.size(); i++) {
		const RenderingShaderContainer::Shader &shader = p_shader_container->shaders[i];
		bool requires_decompression = (shader.code_decompressed_size > 0);
		if (requires_decompression) {
			decompressed_code.resize(shader.code_decompressed_size);
			bool decompressed = p_shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size());
			// GodotNext: rd_mesh_shaders (#178). The stage of this code entry, not stages_vector[i] (stage order).
			ERR_FAIL_COND_V_MSG(!decompressed, ShaderID(), vformat("Failed to decompress code on shader stage %s.", String(SHADER_STAGE_NAMES[shader.shader_stage])));
		}

		if (requires_decompression) {
			shader_info_in.stages_bytecode[shader.shader_stage] = decompressed_code;
		} else {
			shader_info_in.stages_bytecode[shader.shader_stage] = shader.code_compressed_bytes;
		}
	}

	PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER d3d_D3D12CreateRootSignatureDeserializer = (PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12CreateRootSignatureDeserializer");
	ERR_FAIL_NULL_V(d3d_D3D12CreateRootSignatureDeserializer, ShaderID());

	HRESULT res = d3d_D3D12CreateRootSignatureDeserializer(shader_refl_d3d12.root_signature_bytes.ptr(), shader_refl_d3d12.root_signature_bytes.size(), IID_PPV_ARGS(shader_info_in.root_signature_deserializer.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ShaderID(), "D3D12CreateRootSignatureDeserializer failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	ComPtr<ID3D12RootSignature> root_signature;
	res = device->CreateRootSignature(0, shader_refl_d3d12.root_signature_bytes.ptr(), shader_refl_d3d12.root_signature_bytes.size(), IID_PPV_ARGS(shader_info_in.root_signature.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ShaderID(), "CreateRootSignature failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	shader_info_in.root_signature_desc = shader_info_in.root_signature_deserializer->GetRootSignatureDesc();
	shader_info_in.root_signature_crc = shader_refl_d3d12.root_signature_crc;
	// GodotNext: d3d12_rt_pipelines (#121)
	memcpy(shader_info_in.raytracing_stages, shader_refl_d3d12.raytracing_stages, sizeof(shader_info_in.raytracing_stages));
	shader_info_in.has_raytracing_stage_data = shader_refl_d3d12.has_raytracing_stage_data;
	// GodotNext: d3d12_rt_pipelines (#121). Every shader a dispatch reaches must use the global root signature the command
	// list has, and a pipeline's stages and libraries come from several shaders, each compiled with its own root
	// signature. So ray-tracing shaders whose root signatures are the same share one root signature object.
	if (shader_refl.pipeline_type == PIPELINE_TYPE_RAYTRACING) {
		MutexLock lock(raytracing_root_signatures_mutex);
		LocalVector<RaytracingRootSignature> &candidates = raytracing_root_signatures[shader_refl_d3d12.root_signature_crc];
		bool shared = false;
		for (const RaytracingRootSignature &candidate : candidates) {
			if (candidate.bytes == shader_refl_d3d12.root_signature_bytes) {
				shader_info_in.root_signature = candidate.root_signature;
				shared = true;
				break;
			}
		}
		if (!shared) {
			RaytracingRootSignature entry;
			entry.bytes = shader_refl_d3d12.root_signature_bytes;
			entry.root_signature = shader_info_in.root_signature;
			candidates.push_back(entry);
		}
	}

	// Bookkeep.
	ShaderInfo *shader_info_ptr = VersatileResource::allocate<ShaderInfo>(resources_allocator);
	*shader_info_ptr = shader_info_in;
	return ShaderID(shader_info_ptr);
}

uint32_t RenderingDeviceDriverD3D12::shader_get_layout_hash(ShaderID p_shader) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	return shader_info_in->root_signature_crc;
}

// GodotNext: d3d12_rt_pipelines (#121). The larger of the payload as Vulkan measures it and as DXIL lays it out, so
// a library refuses what either would not hold.
uint32_t RenderingDeviceDriverD3D12::shader_get_raytracing_payload_size(ShaderID p_shader, ShaderStage p_stage) const {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	ERR_FAIL_NULL_V(shader_info_in, 0);
	if (p_stage < SHADER_STAGE_RAYGEN || p_stage > SHADER_STAGE_INTERSECTION) {
		return 0;
	}
	const RenderingShaderContainerD3D12::RaytracingStageDataD3D12 &stage_data = shader_info_in->raytracing_stages[p_stage - SHADER_STAGE_RAYGEN];
	return MAX(stage_data.spirv_payload_size, stage_data.payload_size);
}

void RenderingDeviceDriverD3D12::shader_free(ShaderID p_shader) {
	ShaderInfo *shader_info_in = (ShaderInfo *)p_shader.id;
	VersatileResource::free(resources_allocator, shader_info_in);
}

void RenderingDeviceDriverD3D12::shader_destroy_modules(ShaderID p_shader) {
	ShaderInfo *shader_info_in = (ShaderInfo *)p_shader.id;
	shader_info_in->stages_bytecode.clear();
}

/*********************/
/**** UNIFORM SET ****/
/*********************/

RDD::UniformSetID RenderingDeviceDriverD3D12::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	// GodotNext: rd_bindless (#176). The set binds the table's own heap range.
	if (p_uniforms.size() == 1 && p_uniforms[0].type == UNIFORM_TYPE_BINDLESS_TABLE) {
		ERR_FAIL_COND_V(p_uniforms[0].ids.size() != 1, UniformSetID());
		BindlessTableInfo *table = (BindlessTableInfo *)p_uniforms[0].ids[0].id;
		UniformSetInfo *table_set_info = VersatileResource::allocate<UniformSetInfo>(resources_allocator);
		table_set_info->bindless_table = true;
		if (table->type == UNIFORM_TYPE_SAMPLER) {
			table_set_info->sampler_descriptor_heap_alloc = &table->sampler_alloc;
		} else {
			table_set_info->resource_descriptor_heap_alloc = table->resource_alloc;
		}
		return UniformSetID(table_set_info);
	}

	// Pre-bookkeep.
	UniformSetInfo *uniform_set_info = VersatileResource::allocate<UniformSetInfo>(resources_allocator);

	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	const ShaderInfo::UniformSet &uniform_set = shader_info_in->sets[p_set_index];

	// We first gather dynamic arrays in a local array because TightLocalVector's
	// growth is not efficient when the number of elements is unknown.
	UniformSetInfo::DynamicBuffer dynamic_buffers[MAX_DYNAMIC_BUFFERS];
	uint32_t num_dynamic_buffers = 0u;

	// Allocate range for resource descriptors.
	if (uniform_set.resource_descriptor_count > 0) {
		Error err;
		{
			MutexLock lock(resource_descriptor_heap_mutex);

			err = resource_descriptor_heap.allocate(uniform_set.resource_descriptor_count, uniform_set_info->resource_descriptor_heap_alloc);
		}

		if (unlikely(err != OK)) {
			VersatileResource::free(resources_allocator, uniform_set_info);

			ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, UniformSetID(), "Cannot create uniform set because there's not enough room in the RESOURCES descriptor heap.\n"
																		  "Please increase the value of the rendering/rendering_device/d3d12/max_resource_descriptors project setting.");

			ERR_FAIL_V_MSG(UniformSetID(), "Failed to allocate resource descriptors.");
		}
	}

	// Allocate range for sampler descriptors. Since we do not have much space for samplers, and many uniform sets use identical ones, it's very beneficial to cache and reuse them.
	bool create_samplers = false;
	if (uniform_set.sampler_descriptor_count > 0) {
		uint32_t sampler_key = HASH_MURMUR3_SEED;
		for (uint32_t i = 0; i < p_uniforms.size(); i++) {
			const BoundUniform &uniform = p_uniforms[i];

			switch (uniform.type) {
				case UNIFORM_TYPE_SAMPLER: {
					for (uint32_t j = 0; j < uniform.ids.size(); j++) {
						sampler_key = hash_murmur3_one_64(uniform.ids[j].id, sampler_key);
					}
				} break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					for (uint32_t j = 0; j < uniform.ids.size(); j += 2) {
						sampler_key = hash_murmur3_one_64(uniform.ids[j].id, sampler_key);
					}
				} break;
				default: {
				} break;
			}
		}
		sampler_key = hash_fmix32(sampler_key);

		MutexLock lock(sampler_descriptor_heap_mutex);

		RBMap<uint32_t, SamplerDescriptorHeapAllocation>::Iterator find_result = sampler_descriptor_heap_allocations.find(sampler_key);
		if (find_result != sampler_descriptor_heap_allocations.end()) {
			uniform_set_info->sampler_descriptor_heap_alloc = &find_result->value;
			++uniform_set_info->sampler_descriptor_heap_alloc->use_count;
		} else {
			uniform_set_info->sampler_descriptor_heap_alloc = &sampler_descriptor_heap_allocations.insert(sampler_key, SamplerDescriptorHeapAllocation())->get();
			uniform_set_info->sampler_descriptor_heap_alloc->key = sampler_key;

			Error err = sampler_descriptor_heap.allocate(uniform_set.sampler_descriptor_count, *uniform_set_info->sampler_descriptor_heap_alloc);
			if (unlikely(err != OK)) {
				{
					MutexLock resource_descriptor_heap_mutex_lock(resource_descriptor_heap_mutex);

					resource_descriptor_heap.free(uniform_set_info->resource_descriptor_heap_alloc);
				}

				VersatileResource::free(resources_allocator, uniform_set_info);

				ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, UniformSetID(), "Cannot create uniform set because there's not enough room in the SAMPLERS descriptors heap.\n"
																			  "Please increase the value of the rendering/rendering_device/d3d12/max_sampler_descriptors project setting.");

				ERR_FAIL_V_MSG(UniformSetID(), "Failed to allocate sampler descriptors.");
			}

			create_samplers = true;
		}
	}

	ERR_FAIL_COND_V_MSG(p_uniforms.size() > UniformSetInfo::MAX_STATE_REQUIREMENT_UNIFORMS, UniformSetID(),
			vformat("Uniform set exceeds the D3D12 maximum of %d bindings (%d).", UniformSetInfo::MAX_STATE_REQUIREMENT_UNIFORMS, p_uniforms.size()));

	struct NeededState {
		bool is_buffer = false;
		uint64_t shader_uniform_idx_mask[UniformSetInfo::STATE_REQUIREMENT_MASK_WORDS] = {};
		D3D12_RESOURCE_STATES states = {};

		_FORCE_INLINE_ void mark_uniform(uint32_t p_idx) {
			shader_uniform_idx_mask[p_idx >> 6] |= (uint64_t(1) << (p_idx & 63));
		}
	};
	HashMap<ResourceInfo *, NeededState> resource_states;

	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		const BoundUniform &uniform = p_uniforms[i];
		const ShaderInfo::UniformBindingInfo &binding = uniform_set.bindings[i];

		switch (uniform.type) {
			case UNIFORM_TYPE_SAMPLER: {
				if (create_samplers) {
					for (uint32_t j = 0; j < uniform.ids.size(); j++) {
						const D3D12_SAMPLER_DESC &sampler_desc = samplers[uniform.ids[j].id];
						device->CreateSampler(&sampler_desc, get_cpu_handle(uniform_set_info->sampler_descriptor_heap_alloc->cpu_handle, binding.sampler_descriptor_offset + j, sampler_descriptor_heap.increment_size));
					}
				}
			} break;
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j += 2) {
					if (create_samplers) {
						const D3D12_SAMPLER_DESC &sampler_desc = samplers[uniform.ids[j].id];
						device->CreateSampler(&sampler_desc, get_cpu_handle(uniform_set_info->sampler_descriptor_heap_alloc->cpu_handle, binding.sampler_descriptor_offset + (j / 2), sampler_descriptor_heap.increment_size));
					}

					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j + 1].id;
					device->CreateShaderResourceView(texture_info->resource, &texture_info->view_descs.srv, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + (j / 2), resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.mark_uniform(i);
					ns.states |= D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
				}
			} break;
			case UNIFORM_TYPE_TEXTURE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;
					device->CreateShaderResourceView(texture_info->resource, &texture_info->view_descs.srv, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.mark_uniform(i);
					ns.states |= D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
				}
			} break;
			case UNIFORM_TYPE_IMAGE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;
					device->CreateUnorderedAccessView(texture_info->resource, nullptr, &texture_info->view_descs.uav, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.mark_uniform(i);
					ns.states |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				}
			} break;
			case UNIFORM_TYPE_TEXTURE_BUFFER:
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				CRASH_NOW_MSG("Unimplemented!");
			} break;
			case UNIFORM_TYPE_IMAGE_BUFFER: {
				CRASH_NOW_MSG("Unimplemented!");
			} break;
			case UNIFORM_TYPE_UNIFORM_BUFFER:
			case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
				BufferInfo *buf_info = (BufferInfo *)uniform.ids[0].id;

				if (uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER) {
					ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER instead of UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC.");

					D3D12_CONSTANT_BUFFER_VIEW_DESC cbv_desc = {};
					cbv_desc.BufferLocation = buf_info->gpu_virtual_address;
					cbv_desc.SizeInBytes = STEPIFY(buf_info->size, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

					device->CreateConstantBufferView(&cbv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
				} else {
					ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC instead of UNIFORM_TYPE_UNIFORM_BUFFER.");
					ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
							"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

					UniformSetInfo::DynamicBuffer &dynamic_buffer = dynamic_buffers[num_dynamic_buffers++];
					dynamic_buffer.info = (const BufferDynamicInfo *)buf_info;
					dynamic_buffer.binding = i;
				}

				NeededState &ns = resource_states[buf_info];
				ns.is_buffer = true;
				ns.mark_uniform(i);
				ns.states |= D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			} break;
			case UNIFORM_TYPE_STORAGE_BUFFER:
			case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				BufferInfo *buf_info = (BufferInfo *)uniform.ids[0].id;

				if (uniform.type == UNIFORM_TYPE_STORAGE_BUFFER) {
					ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER instead of UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC.");

					// Create UAV or SRV depending on whether the uniform is writable.
					if (binding.writable) {
						D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
						uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
						uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
						uav_desc.Buffer.FirstElement = 0;
						uav_desc.Buffer.NumElements = (buf_info->size + 3u) / 4u;
						uav_desc.Buffer.StructureByteStride = 0;
						uav_desc.Buffer.CounterOffsetInBytes = 0;
						uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
						device->CreateUnorderedAccessView(buf_info->resource, nullptr, &uav_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
					} else {
						D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
						srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
						srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
						srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
						srv_desc.Buffer.FirstElement = 0;
						srv_desc.Buffer.NumElements = (buf_info->size + 3u) / 4u;
						srv_desc.Buffer.StructureByteStride = 0;
						srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
						device->CreateShaderResourceView(buf_info->resource, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
					}

				} else {
					ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC instead of UNIFORM_TYPE_STORAGE_BUFFER.");
					ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
							"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

					UniformSetInfo::DynamicBuffer &dynamic_buffer = dynamic_buffers[num_dynamic_buffers++];
					dynamic_buffer.info = (const BufferDynamicInfo *)buf_info;
					dynamic_buffer.binding = i;
				}

				NeededState &ns = resource_states[buf_info];
				ns.mark_uniform(i);
				ns.is_buffer = true;
				ns.states |= (binding.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
			} break;
			case UNIFORM_TYPE_INPUT_ATTACHMENT: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;

					device->CreateShaderResourceView(texture_info->resource, &texture_info->view_descs.srv, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.mark_uniform(i);
					ns.states |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
				}
			} break;
			// GodotNext: d3d12_dxr (#118). A RaytracingAccelerationStructure SRV names the structure by GPU
			// virtual address, with no resource. The structure's buffer never changes state, so it adds no
			// state requirement.
			case UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
				const AccelerationStructureInfo *as_info = (const AccelerationStructureInfo *)uniform.ids[0].id;
				ERR_FAIL_NULL_V(as_info, UniformSetID());
				D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
				srv_desc.Format = DXGI_FORMAT_UNKNOWN;
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv_desc.RaytracingAccelerationStructure.Location = as_info->gpu_virtual_address;
				device->CreateShaderResourceView(nullptr, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
			} break;
			default: {
				DEV_ASSERT(false);
			}
		}
	}

	uniform_set_info->dynamic_buffers.resize(num_dynamic_buffers);
	for (size_t i = 0u; i < num_dynamic_buffers; ++i) {
		uniform_set_info->dynamic_buffers[i] = dynamic_buffers[i];
	}

	{
		uniform_set_info->resource_states.reserve(resource_states.size());
		for (const KeyValue<ResourceInfo *, NeededState> &E : resource_states) {
			UniformSetInfo::StateRequirement sr;
			sr.resource = E.key;
			sr.is_buffer = E.value.is_buffer;
			sr.states = E.value.states;
			for (uint32_t w = 0; w < UniformSetInfo::STATE_REQUIREMENT_MASK_WORDS; w++) {
				sr.shader_uniform_idx_mask[w] = E.value.shader_uniform_idx_mask[w];
			}
			uniform_set_info->resource_states.push_back(sr);
		}
	}

	return UniformSetID(uniform_set_info);
}

void RenderingDeviceDriverD3D12::uniform_set_free(UniformSetID p_uniform_set) {
	UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_set.id;

	// GodotNext: rd_bindless (#176). The table owns its heap range.
	if (uniform_set_info->bindless_table) {
		VersatileResource::free(resources_allocator, uniform_set_info);
		return;
	}

	if (uniform_set_info->resource_descriptor_heap_alloc.virtual_alloc_handle != 0) {
		MutexLock lock(resource_descriptor_heap_mutex);

		resource_descriptor_heap.free(uniform_set_info->resource_descriptor_heap_alloc);
	}

	if (uniform_set_info->sampler_descriptor_heap_alloc != nullptr) {
		MutexLock lock(sampler_descriptor_heap_mutex);

		if ((--uniform_set_info->sampler_descriptor_heap_alloc->use_count) == 0) {
			sampler_descriptor_heap.free(*uniform_set_info->sampler_descriptor_heap_alloc);
			sampler_descriptor_heap_allocations.erase(uniform_set_info->sampler_descriptor_heap_alloc->key);
		}
	}

	VersatileResource::free(resources_allocator, uniform_set_info);
}

uint32_t RenderingDeviceDriverD3D12::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	uint32_t mask = 0u;
	uint32_t shift = 0u;
#ifdef DEV_ENABLED
	uint32_t curr_dynamic_offset = 0u;
#endif

	for (uint32_t i = 0; i < p_set_count; i++) {
		const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[i].id;
		// At this point this assert should already have been validated.
		DEV_ASSERT(curr_dynamic_offset + usi->dynamic_buffers.size() <= MAX_DYNAMIC_BUFFERS);

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : usi->dynamic_buffers) {
			DEV_ASSERT(dynamic_buffer.info->frame_idx < 16u);
			mask |= dynamic_buffer.info->frame_idx << shift;
			shift += 4u;
		}
#ifdef DEV_ENABLED
		curr_dynamic_offset += usi->dynamic_buffers.size();
#endif
	}

	return mask;
}

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	if (barrier_capabilities.enhanced_barriers_supported) {
		return;
	}

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const UniformSetInfo *uniform_set_info = (const UniformSetInfo *)p_uniform_set.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	const ShaderInfo::UniformSet &shader_set = shader_info_in->sets[p_set_index];

	for (const UniformSetInfo::StateRequirement &sr : uniform_set_info->resource_states) {
#ifdef DEV_ENABLED
		{
			uint32_t stages = 0;
			D3D12_RESOURCE_STATES wanted_state = {};
			bool writable = false;
			// Doing the full loop for debugging since the real one below may break early,
			// but we want an exhaustive check
			for (uint32_t word = 0; word < UniformSetInfo::STATE_REQUIREMENT_MASK_WORDS; word++) {
				uint64_t inv_uniforms_mask = ~sr.shader_uniform_idx_mask[word]; // Inverting the mask saves operations.
				for (uint32_t bit = 0; inv_uniforms_mask != UINT64_MAX; bit++) {
					uint64_t bit_mask = ((uint64_t)1 << bit);
					if (likely((inv_uniforms_mask & bit_mask))) {
						continue;
					}
					inv_uniforms_mask |= bit_mask;

					uint32_t uniform_idx = word * 64 + bit;
					if (unlikely(uniform_idx >= shader_set.bindings.size())) {
						break;
					}

					const ShaderInfo::UniformBindingInfo &binding = shader_set.bindings[uniform_idx];
					if (unlikely(!binding.stages)) {
						continue;
					}

					if (stages) { // Second occurrence at least?
						CRASH_COND_MSG(binding.writable != writable, "A resource is used in the same uniform set both as R/O and R/W. That's not supported and shouldn't happen.");
						CRASH_COND_MSG(sr.states != wanted_state, "A resource is used in the same uniform set with different resource states. The code needs to be enhanced to support that.");
					} else {
						wanted_state = sr.states;
						stages |= binding.stages;
						writable = binding.writable;
					}

					DEV_ASSERT((wanted_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == (bool)(wanted_state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
				}
			}
		}
#endif

		// We may have assumed D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE for a resource,
		// because at uniform set creation time we couldn't know for sure which stages
		// it would be used in (due to the fact that a set can be created against a different,
		// albeit compatible, shader, which may make a different usage in the end).
		// However, now we know and can exclude up to one unneeded states.

		// TODO: If subresources involved already in the needed states, or scheduled for it,
		// maybe it's more optimal not to do anything here

		uint32_t stages = 0;
		D3D12_RESOURCE_STATES wanted_state = {};
		for (uint32_t word = 0; word < UniformSetInfo::STATE_REQUIREMENT_MASK_WORDS; word++) {
			uint64_t inv_uniforms_mask = ~sr.shader_uniform_idx_mask[word]; // Inverting the mask saves operations.
			for (uint32_t bit = 0; inv_uniforms_mask != UINT64_MAX; bit++) {
				uint64_t bit_mask = ((uint64_t)1 << bit);
				if (likely((inv_uniforms_mask & bit_mask))) {
					continue;
				}
				inv_uniforms_mask |= bit_mask;

				uint32_t uniform_idx = word * 64 + bit;
				if (unlikely(uniform_idx >= shader_set.bindings.size())) {
					break;
				}

				const ShaderInfo::UniformBindingInfo &binding = shader_set.bindings[uniform_idx];
				if (unlikely(!binding.stages)) {
					continue;
				}

				D3D12_RESOURCE_STATES binding_state = {};
				switch (binding.type) {
					case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE:
					case UNIFORM_TYPE_TEXTURE: {
						binding_state = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
					} break;
					case UNIFORM_TYPE_IMAGE: {
						binding_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					} break;
					case UNIFORM_TYPE_UNIFORM_BUFFER:
					case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
						binding_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
					} break;
					case UNIFORM_TYPE_STORAGE_BUFFER:
					case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
						binding_state = binding.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
					} break;
					case UNIFORM_TYPE_INPUT_ATTACHMENT: {
						binding_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					} break;
					default: {
						binding_state = sr.states;
					} break;
				}

				wanted_state |= binding_state;
				stages |= binding.stages;
			}
		}

		if (likely(wanted_state)) {
			if ((wanted_state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) && wanted_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
				// Never emit an illegal UAV | read state combination to ResourceBarrier.
				wanted_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			}
			if ((wanted_state & D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)) {
				if (stages == SHADER_STAGE_VERTEX_BIT || stages == SHADER_STAGE_COMPUTE_BIT) {
					D3D12_RESOURCE_STATES unneeded_states = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					wanted_state &= ~unneeded_states;
				} else if (stages == SHADER_STAGE_FRAGMENT_BIT) {
					D3D12_RESOURCE_STATES unneeded_states = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					wanted_state &= ~unneeded_states;
				}
			}

			if (likely(wanted_state)) {
				if (sr.is_buffer) {
					_resource_transition_batch(cmd_buf_info, sr.resource, 0, 1, wanted_state);
				} else {
					TextureInfo *tex_info = (TextureInfo *)sr.resource;
					uint32_t planes = 1;
					if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
						planes = format_get_plane_count(tex_info->format);
					}
					for (uint32_t i = 0; i < tex_info->layers; i++) {
						for (uint32_t j = 0; j < tex_info->mipmaps; j++) {
							uint32_t subresource = D3D12CalcSubresource(tex_info->base_mip + j, tex_info->base_layer + i, 0, tex_info->desc.MipLevels, tex_info->desc.ArraySize());
							_resource_transition_batch(cmd_buf_info, tex_info, subresource, planes, wanted_state);
						}
					}
				}
			}
		}
	}

	if (p_set_index == shader_info_in->sets.size() - 1) {
		_resource_transitions_flush(cmd_buf_info);
	}
}

void RenderingDeviceDriverD3D12::_command_check_descriptor_sets(CommandBufferID p_cmd_buffer) {
	DEV_ASSERT(segment_begun && "Unable to use commands that rely on descriptors because a segment was never begun.");

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!cmd_buf_info->descriptor_heaps_set) {
		// Set descriptor heaps for the command buffer if they haven't been set yet.
		ID3D12DescriptorHeap *heaps[] = {
			resource_descriptor_heap.heap.Get(),
			sampler_descriptor_heap.heap.Get(),
		};

		cmd_buf_info->cmd_list->SetDescriptorHeaps(2, heaps);
		cmd_buf_info->descriptor_heaps_set = true;
	}
}

/******************/
/**** TRANSFER ****/
/******************/

RenderingDeviceDriverD3D12::DescriptorHeap::Allocation RenderingDeviceDriverD3D12::_command_allocate_per_frame_descriptor() {
	FrameInfo &f = frames[frame_idx];
	if (f.descriptor_allocation_count < f.descriptor_allocations.size()) {
		uint32_t allocation_index = f.descriptor_allocation_count;
		++f.descriptor_allocation_count;
		return f.descriptor_allocations[allocation_index];
	} else {
		DescriptorHeap::Allocation descriptor_allocation = {};

		Error err;
		{
			MutexLock lock(resource_descriptor_heap_mutex);

			err = resource_descriptor_heap.allocate(1, descriptor_allocation);
		}

		ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, DescriptorHeap::Allocation(), "Cannot allocate per frame descriptor because there's not enough room in the RESOURCES descriptor heap.\n"
																					"Please increase the value of the rendering/rendering_device/d3d12/max_resource_descriptors project setting.");

		ERR_FAIL_COND_V_MSG(err != OK, DescriptorHeap::Allocation(), "Failed to allocate per frame descriptor.");

		f.descriptor_allocations.push_back(descriptor_allocation);
		f.descriptor_allocation_count = f.descriptor_allocations.size();

		return descriptor_allocation;
	}
}

/************************/
/**** BINDLESS TABLE ****/
/************************/

// GodotNext: rd_bindless (#176)

void RenderingDeviceDriverD3D12::_bindless_write_null(const BindlessTableInfo *p_table, uint32_t p_slot) {
	switch (p_table->type) {
		case UNIFORM_TYPE_TEXTURE: {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
			srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv_desc.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(nullptr, &srv_desc, get_cpu_handle(p_table->resource_alloc.cpu_handle, p_slot, resource_descriptor_heap.increment_size));
		} break;
		case UNIFORM_TYPE_STORAGE_BUFFER: {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
			srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
			srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv_desc.Buffer.NumElements = 1;
			srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			device->CreateShaderResourceView(nullptr, &srv_desc, get_cpu_handle(p_table->resource_alloc.cpu_handle, p_slot, resource_descriptor_heap.increment_size));
		} break;
		case UNIFORM_TYPE_SAMPLER: {
			D3D12_SAMPLER_DESC sampler_desc = {};
			sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
			sampler_desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
			sampler_desc.MaxLOD = D3D12_FLOAT32_MAX;
			device->CreateSampler(&sampler_desc, get_cpu_handle(p_table->sampler_alloc.cpu_handle, p_slot, sampler_descriptor_heap.increment_size));
		} break;
		default: {
			ERR_FAIL();
		}
	}
}

RDD::BindlessTableID RenderingDeviceDriverD3D12::bindless_table_create(UniformType p_type, uint32_t p_capacity) {
	ERR_FAIL_COND_V(!has_feature(SUPPORTS_BINDLESS), BindlessTableID());
	ERR_FAIL_COND_V(p_capacity == 0 || p_capacity > limit_get(RDBindless::get_capacity_limit(p_type)), BindlessTableID());

	BindlessTableInfo *table = memnew(BindlessTableInfo);
	table->type = p_type;
	table->capacity = p_capacity;

	// The table takes a whole range of the bindless reservation, the root-signature range's size whatever its
	// capacity, so the range never reaches past the table into other descriptors or the end of the heap.
	bool taken;
	if (p_type == UNIFORM_TYPE_SAMPLER) {
		table->range_size = RenderingShaderContainerD3D12::BINDLESS_SAMPLER_RANGE_SIZE;
		MutexLock lock(sampler_descriptor_heap_mutex);
		taken = bindless_sampler_reservation.take(sampler_descriptor_heap, table->sampler_alloc);
	} else {
		table->range_size = RenderingShaderContainerD3D12::BINDLESS_RESOURCE_RANGE_SIZE;
		MutexLock lock(resource_descriptor_heap_mutex);
		taken = bindless_resource_reservation.take(resource_descriptor_heap, table->resource_alloc);
	}
	if (!taken) {
		memdelete(table);
		static_assert(BindlessCapabilities::RESOURCE_DESCRIPTORS == 2 * RenderingShaderContainerD3D12::BINDLESS_RESOURCE_RANGE_SIZE && BindlessCapabilities::SAMPLER_DESCRIPTORS == RenderingShaderContainerD3D12::BINDLESS_SAMPLER_RANGE_SIZE, "The message below names the table counts.");
		ERR_FAIL_V_MSG(BindlessTableID(), vformat("Cannot create the bindless table: Direct3D 12 holds two texture or storage-buffer tables and one sampler table at a time, and every %s table it has room for exists. Free one first.", p_type == UNIFORM_TYPE_SAMPLER ? "sampler" : "texture or storage-buffer"));
	}

	// Every entry starts as a null descriptor, so a shader that reads a free slot by mistake reads zeros.
	for (uint32_t slot = 0; slot < table->range_size; slot++) {
		_bindless_write_null(table, slot);
	}
	return BindlessTableID(table);
}

void RenderingDeviceDriverD3D12::bindless_table_write(BindlessTableID p_table, uint32_t p_slot, ID p_resource) {
	const BindlessTableInfo *table = (const BindlessTableInfo *)p_table.id;
	ERR_FAIL_UNSIGNED_INDEX(p_slot, table->capacity);

	switch (table->type) {
		case UNIFORM_TYPE_TEXTURE: {
			const TextureInfo *texture_info = (const TextureInfo *)p_resource.id;
			device->CreateShaderResourceView(texture_info->resource, &texture_info->view_descs.srv, get_cpu_handle(table->resource_alloc.cpu_handle, p_slot, resource_descriptor_heap.increment_size));
		} break;
		case UNIFORM_TYPE_STORAGE_BUFFER: {
			// A raw view, as uniform_set_create() makes for a read-only storage buffer.
			const BufferInfo *buf_info = (const BufferInfo *)p_resource.id;
			D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
			srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
			srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv_desc.Buffer.FirstElement = 0;
			srv_desc.Buffer.NumElements = (buf_info->size + 3u) / 4u;
			srv_desc.Buffer.StructureByteStride = 0;
			srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			device->CreateShaderResourceView(buf_info->resource, &srv_desc, get_cpu_handle(table->resource_alloc.cpu_handle, p_slot, resource_descriptor_heap.increment_size));
		} break;
		case UNIFORM_TYPE_SAMPLER: {
			const D3D12_SAMPLER_DESC &sampler_desc = samplers[p_resource.id];
			device->CreateSampler(&sampler_desc, get_cpu_handle(table->sampler_alloc.cpu_handle, p_slot, sampler_descriptor_heap.increment_size));
		} break;
		default: {
			ERR_FAIL();
		}
	}
}

void RenderingDeviceDriverD3D12::bindless_table_free(BindlessTableID p_table) {
	BindlessTableInfo *table = (BindlessTableInfo *)p_table.id;
	if (table->type == UNIFORM_TYPE_SAMPLER) {
		MutexLock lock(sampler_descriptor_heap_mutex);
		bindless_sampler_reservation.give_back(table->sampler_alloc);
	} else {
		MutexLock lock(resource_descriptor_heap_mutex);
		bindless_resource_reservation.give_back(table->resource_alloc);
	}
	memdelete(table);
}

uint64_t RenderingDeviceDriverD3D12::bindless_table_get_memory_usage(BindlessTableID p_table) const {
	const BindlessTableInfo *table = (const BindlessTableInfo *)p_table.id;
	const uint32_t increment_size = table->type == UNIFORM_TYPE_SAMPLER ? sampler_descriptor_heap.increment_size : resource_descriptor_heap.increment_size;
	return uint64_t(table->range_size) * increment_size;
}

void RenderingDeviceDriverD3D12::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buf_info);
	}

	// UAVs require the offset to be aligned to 16 bytes
	const uint64_t view_offset = p_offset & ~uint64_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT - 1);
	const uint64_t view_size = (p_offset - view_offset) + p_size;

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
	uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav_desc.Buffer.FirstElement = view_offset / 4;
	uav_desc.Buffer.NumElements = (view_size + 3) / 4;
	uav_desc.Buffer.StructureByteStride = 0;
	uav_desc.Buffer.CounterOffsetInBytes = 0;
	uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	device->CreateUnorderedAccessView(
			buf_info->resource,
			nullptr,
			&uav_desc,
			cmd_buf_info->uav_alloc.cpu_handle);

	DescriptorHeap::Allocation shader_visible_descriptor_allocation = _command_allocate_per_frame_descriptor();
	ERR_FAIL_COND(shader_visible_descriptor_allocation.virtual_alloc_handle == 0);

	device->CopyDescriptorsSimple(
			1,
			shader_visible_descriptor_allocation.cpu_handle,
			cmd_buf_info->uav_alloc.cpu_handle,
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	// due to alignment rules the UAV is sometimes bigger than the area we want to clear, limit the clear
	D3D12_RECT clear_rect = {};
	bool clear_full_uav = view_offset == p_offset;

	if (!clear_full_uav) {
		clear_rect.left = LONG((p_offset - view_offset) / 4);
		clear_rect.right = LONG(clear_rect.left + p_size / 4);
		clear_rect.top = 0;
		clear_rect.bottom = 1;
	}

	static const UINT values[4] = {};
	cmd_buf_info->cmd_list->ClearUnorderedAccessViewUint(
			shader_visible_descriptor_allocation.gpu_handle,
			cmd_buf_info->uav_alloc.cpu_handle,
			buf_info->resource,
			values,
			clear_full_uav ? 0 : 1,
			clear_full_uav ? nullptr : &clear_rect);
}

void RenderingDeviceDriverD3D12::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_buf_locfer, VectorView<BufferCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *src_buf_info = (BufferInfo *)p_src_buffer.id;
	BufferInfo *buf_loc_info = (BufferInfo *)p_buf_locfer.id;

	if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		_resource_transition_batch(cmd_buf_info, src_buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
		_resource_transition_batch(cmd_buf_info, buf_loc_info, 0, 1, D3D12_RESOURCE_STATE_COPY_DEST);
		_resource_transitions_flush(cmd_buf_info);
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		cmd_buf_info->cmd_list->CopyBufferRegion(buf_loc_info->resource, p_regions[i].dst_offset, src_buf_info->resource, p_regions[i].src_offset, p_regions[i].size);
	}
}

void RenderingDeviceDriverD3D12::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *src_tex_info = (TextureInfo *)p_src_texture.id;
	TextureInfo *dst_tex_info = (TextureInfo *)p_dst_texture.id;

	if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		// Batch all barrier transitions for the textures before performing the copies.
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			uint32_t layer_count = MIN(p_regions[i].src_subresources.layer_count, p_regions[i].dst_subresources.layer_count);
			for (uint32_t j = 0; j < layer_count; j++) {
				UINT src_subresource = _compute_subresource_from_layers(src_tex_info, p_regions[i].src_subresources, j);
				UINT dst_subresource = _compute_subresource_from_layers(dst_tex_info, p_regions[i].dst_subresources, j);
				_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
				_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_COPY_DEST);
			}
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	CD3DX12_BOX src_box;
	for (uint32_t i = 0; i < p_regions.size(); i++) {
		uint32_t layer_count = MIN(p_regions[i].src_subresources.layer_count, p_regions[i].dst_subresources.layer_count);
		for (uint32_t j = 0; j < layer_count; j++) {
			UINT src_subresource = _compute_subresource_from_layers(src_tex_info, p_regions[i].src_subresources, j);
			UINT dst_subresource = _compute_subresource_from_layers(dst_tex_info, p_regions[i].dst_subresources, j);
			CD3DX12_TEXTURE_COPY_LOCATION src_location(src_tex_info->resource, src_subresource);
			CD3DX12_TEXTURE_COPY_LOCATION dst_location(dst_tex_info->resource, dst_subresource);

			// Detect whole-subresource copies so we can pass nullptr instead of an
			// explicit box. Some D3D12 drivers reject full-box copies on the
			// smallest block-compressed mips. I think this is because for compressed formats you need copy
			// at block granularity, and the box calculation may end up with an invalid box.
			// Copying the full resource allows it to calculate the box itself and avoid the issue.
			const uint32_t src_mip_abs = src_tex_info->base_mip + p_regions[i].src_subresources.mipmap;
			const uint32_t src_sub_width = MAX(1U, uint32_t(src_tex_info->desc.Width >> src_mip_abs));
			const uint32_t src_sub_height = (src_tex_info->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
					? 1U
					: MAX(1U, uint32_t(src_tex_info->desc.Height) >> src_mip_abs);
			const uint32_t src_sub_depth = (src_tex_info->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
					? MAX(1U, uint32_t(src_tex_info->desc.DepthOrArraySize) >> src_mip_abs)
					: 1U;

			const bool full_subresource =
					p_regions[i].src_offset == Vector3i() &&
					p_regions[i].dst_offset == Vector3i() &&
					p_regions[i].size.x == int32_t(src_sub_width) &&
					p_regions[i].size.y == int32_t(src_sub_height) &&
					p_regions[i].size.z == int32_t(src_sub_depth);

			if (full_subresource) {
				cmd_buf_info->cmd_list->CopyTextureRegion(&dst_location, 0, 0, 0, &src_location, nullptr);
			} else {
				src_box.left = p_regions[i].src_offset.x;
				src_box.top = p_regions[i].src_offset.y;
				src_box.front = p_regions[i].src_offset.z;
				src_box.right = p_regions[i].src_offset.x + p_regions[i].size.x;
				src_box.bottom = p_regions[i].src_offset.y + p_regions[i].size.y;
				src_box.back = p_regions[i].src_offset.z + p_regions[i].size.z;
				cmd_buf_info->cmd_list->CopyTextureRegion(&dst_location, p_regions[i].dst_offset.x, p_regions[i].dst_offset.y, p_regions[i].dst_offset.z, &src_location, &src_box);
			}
		}
	}
}

void RenderingDeviceDriverD3D12::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *src_tex_info = (TextureInfo *)p_src_texture.id;
	TextureInfo *dst_tex_info = (TextureInfo *)p_dst_texture.id;

	UINT src_subresource = D3D12CalcSubresource(p_src_mipmap, p_src_layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());
	UINT dst_subresource = D3D12CalcSubresource(p_dst_mipmap, p_dst_layer, 0, dst_tex_info->desc.MipLevels, dst_tex_info->desc.ArraySize());
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_DEST);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ResolveSubresource(dst_tex_info->resource, dst_subresource, src_tex_info->resource, src_subresource, RD_TO_D3D12_FORMAT[src_tex_info->format].general_format);
}

void RenderingDeviceDriverD3D12::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->main_texture) {
		tex_info = tex_info->main_texture;
	}

	auto _transition_subresources = [&](D3D12_RESOURCE_STATES p_new_state) {
		for (uint32_t i = 0; i < p_subresources.layer_count; i++) {
			for (uint32_t j = 0; j < p_subresources.mipmap_count; j++) {
				UINT subresource = D3D12CalcSubresource(
						p_subresources.base_mipmap + j,
						p_subresources.base_layer + i,
						0,
						tex_info->desc.MipLevels,
						tex_info->desc.ArraySize());
				_resource_transition_batch(cmd_buf_info, tex_info, subresource, 1, p_new_state);
			}
		}
		_resource_transitions_flush(cmd_buf_info);
	};

	if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
		if (!barrier_capabilities.enhanced_barriers_supported) {
			_transition_subresources(D3D12_RESOURCE_STATE_RENDER_TARGET);
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = _make_rtv_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			rtv_desc.Format = tex_info->view_descs.uav.Format;
			device->CreateRenderTargetView(
					tex_info->resource,
					&rtv_desc,
					cmd_buf_info->rtv_alloc.cpu_handle);

			cmd_buf_info->cmd_list->ClearRenderTargetView(
					cmd_buf_info->rtv_alloc.cpu_handle,
					p_color.as_float4_buffer(),
					0,
					nullptr);
		}
	} else if (tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
		// Clear via UAV.
		_command_check_descriptor_sets(p_cmd_buffer);

		if (!barrier_capabilities.enhanced_barriers_supported) {
			_transition_subresources(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = _make_ranged_uav_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			device->CreateUnorderedAccessView(
					tex_info->resource,
					nullptr,
					&uav_desc,
					cmd_buf_info->uav_alloc.cpu_handle);

			DescriptorHeap::Allocation shader_visible_descriptor_allocation = _command_allocate_per_frame_descriptor();
			ERR_FAIL_COND(shader_visible_descriptor_allocation.virtual_alloc_handle == 0);

			device->CopyDescriptorsSimple(
					1,
					shader_visible_descriptor_allocation.cpu_handle,
					cmd_buf_info->uav_alloc.cpu_handle,
					D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

			cmd_buf_info->cmd_list->ClearUnorderedAccessViewFloat(
					shader_visible_descriptor_allocation.gpu_handle,
					cmd_buf_info->uav_alloc.cpu_handle,
					tex_info->resource,
					p_color.as_float4_buffer(),
					0,
					nullptr);
		}
	} else {
		ERR_FAIL_MSG("Cannot clear texture because its format does not support UAV writes. You'll need to update its contents through another method.");
	}
}

void RenderingDeviceDriverD3D12::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->main_texture) {
		tex_info = tex_info->main_texture;
	}

	if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		if (!barrier_capabilities.enhanced_barriers_supported) {
			uint32_t num_planes = format_get_plane_count(tex_info->format);

			for (uint32_t i = 0; i < p_subresources.layer_count; i++) {
				for (uint32_t j = 0; j < p_subresources.mipmap_count; j++) {
					UINT subresource = D3D12CalcSubresource(
							p_subresources.base_mipmap + j,
							p_subresources.base_layer + i,
							0,
							tex_info->desc.MipLevels,
							tex_info->desc.ArraySize());
					_resource_transition_batch(cmd_buf_info, tex_info, subresource, num_planes, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				}
			}
			_resource_transitions_flush(cmd_buf_info);
		}

		D3D12_CLEAR_FLAGS clear_flags = {};
		if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT)) {
			clear_flags |= D3D12_CLEAR_FLAG_DEPTH;
		}
		if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT)) {
			clear_flags |= D3D12_CLEAR_FLAG_STENCIL;
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = _make_dsv_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			device->CreateDepthStencilView(
					tex_info->resource,
					&dsv_desc,
					cmd_buf_info->dsv_alloc.cpu_handle);

			cmd_buf_info->cmd_list->ClearDepthStencilView(
					cmd_buf_info->dsv_alloc.cpu_handle,
					clear_flags,
					p_depth,
					p_stencil,
					0,
					nullptr);
		}
	} else {
		ERR_FAIL_MSG("Cannot clear depth because the texture was not created with the depth attachment bit. You'll need to update its contents through another method.");
	}
}

void RenderingDeviceDriverD3D12::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buf_info = (BufferInfo *)p_src_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_dst_texture.id;

	if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
	}

	uint32_t block_w = 0, block_h = 0;
	get_compressed_image_format_block_dimensions(tex_info->format, block_w, block_h);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		DEV_ASSERT((p_regions[i].buffer_offset & (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) == 0 && "Buffer offset must be aligned to 512 bytes. See API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT.");
		DEV_ASSERT((p_regions[i].row_pitch & (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) == 0 && "Row pitch must be aligned to 256 bytes. See API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP.");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT src_footprint = {};
		src_footprint.Offset = p_regions[i].buffer_offset;
		src_footprint.Footprint = CD3DX12_SUBRESOURCE_FOOTPRINT(
				RD_TO_D3D12_FORMAT[tex_info->format].family,
				STEPIFY(p_regions[i].texture_region_size.x, block_w),
				STEPIFY(p_regions[i].texture_region_size.y, block_h),
				p_regions[i].texture_region_size.z,
				p_regions[i].row_pitch);

		CD3DX12_TEXTURE_COPY_LOCATION copy_src(buf_info->resource, src_footprint);

		UINT dst_subresource = D3D12CalcSubresource(
				p_regions[i].texture_subresource.mipmap,
				p_regions[i].texture_subresource.layer,
				_compute_plane_slice(tex_info->format, p_regions[i].texture_subresource.aspect),
				tex_info->desc.MipLevels,
				tex_info->desc.ArraySize());

		if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
			_resource_transition_batch(cmd_buf_info, tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_COPY_DEST);
			_resource_transitions_flush(cmd_buf_info);
		}

		CD3DX12_TEXTURE_COPY_LOCATION copy_dst(tex_info->resource, dst_subresource);

		cmd_buf_info->cmd_list->CopyTextureRegion(
				&copy_dst,
				p_regions[i].texture_offset.x,
				p_regions[i].texture_offset.y,
				p_regions[i].texture_offset.z,
				&copy_src,
				nullptr);
	}
}

void RenderingDeviceDriverD3D12::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_buf_locfer, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_src_texture.id;
	BufferInfo *buf_info = (BufferInfo *)p_buf_locfer.id;

	if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_DEST);
	}

	uint32_t block_w = 0, block_h = 0;
	get_compressed_image_format_block_dimensions(tex_info->format, block_w, block_h);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		DEV_ASSERT((p_regions[i].buffer_offset & (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) == 0 && "Buffer offset must be aligned to 512 bytes. See API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT.");
		DEV_ASSERT((p_regions[i].row_pitch & (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) == 0 && "Row pitch must be aligned to 256 bytes. See API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP.");

		UINT src_subresource = D3D12CalcSubresource(
				p_regions[i].texture_subresource.mipmap,
				p_regions[i].texture_subresource.layer,
				_compute_plane_slice(tex_info->format, p_regions[i].texture_subresource.aspect),
				tex_info->desc.MipLevels,
				tex_info->desc.ArraySize());

		if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
			_resource_transition_batch(cmd_buf_info, tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
			_resource_transitions_flush(cmd_buf_info);
		}

		CD3DX12_TEXTURE_COPY_LOCATION copy_src(tex_info->resource, src_subresource);

		CD3DX12_BOX src_box(
				p_regions[i].texture_offset.x,
				p_regions[i].texture_offset.y,
				p_regions[i].texture_offset.z,
				p_regions[i].texture_offset.x + STEPIFY(p_regions[i].texture_region_size.x, block_w),
				p_regions[i].texture_offset.y + STEPIFY(p_regions[i].texture_region_size.y, block_h),
				p_regions[i].texture_offset.z + p_regions[i].texture_region_size.z);

		bool full_box =
				src_box.left == 0 &&
				src_box.top == 0 &&
				src_box.front == 0 &&
				src_box.right == tex_info->desc.Width &&
				src_box.bottom == tex_info->desc.Height &&
				src_box.back == tex_info->desc.Depth();

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT dst_footprint = {};
		dst_footprint.Offset = p_regions[i].buffer_offset;
		dst_footprint.Footprint.Format = RD_TO_D3D12_FORMAT[tex_info->format].family;
		dst_footprint.Footprint.Width = STEPIFY(p_regions[i].texture_region_size.x, block_w);
		dst_footprint.Footprint.Height = STEPIFY(p_regions[i].texture_region_size.y, block_h);
		dst_footprint.Footprint.Depth = p_regions[i].texture_region_size.z;
		dst_footprint.Footprint.RowPitch = p_regions[i].row_pitch;

		CD3DX12_TEXTURE_COPY_LOCATION copy_dst(buf_info->resource, dst_footprint);

		cmd_buf_info->cmd_list->CopyTextureRegion(
				&copy_dst,
				0,
				0,
				0,
				&copy_src,
				full_box ? nullptr : &src_box);
	}
}

/******************/
/**** PIPELINE ****/
/******************/

void RenderingDeviceDriverD3D12::pipeline_free(PipelineID p_pipeline) {
	PipelineInfo *pipeline_info = (PipelineInfo *)(p_pipeline.id);
	memdelete(pipeline_info);
}

// ----- BINDING -----

void RenderingDeviceDriverD3D12::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_dst_first_index, VectorView<uint32_t> p_data) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	if (!shader_info_in->dxil_push_constant_size) {
		return;
	}
	if (shader_info_in->pipeline_type == PIPELINE_TYPE_COMPUTE) {
		cmd_buf_info->cmd_list->SetComputeRoot32BitConstants(0, p_data.size(), p_data.ptr(), p_dst_first_index);
	} else if (shader_info_in->pipeline_type == PIPELINE_TYPE_RASTERIZATION) {
		cmd_buf_info->cmd_list->SetGraphicsRoot32BitConstants(0, p_data.size(), p_data.ptr(), p_dst_first_index);
	} else if (shader_info_in->pipeline_type == PIPELINE_TYPE_RAYTRACING) {
		// GodotNext: d3d12_rt_pipelines (#121). The global root signature is the compute root signature.
		cmd_buf_info->cmd_list->SetComputeRoot32BitConstants(0, p_data.size(), p_data.ptr(), p_dst_first_index);
	} else {
		ERR_FAIL_MSG("This pipeline type is not currently supported by the D3D12 driver.");
	}
}

// ----- CACHE -----

bool RenderingDeviceDriverD3D12::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	return false;
}

void RenderingDeviceDriverD3D12::pipeline_cache_free() {
	ERR_FAIL_MSG("Not implemented.");
}

size_t RenderingDeviceDriverD3D12::pipeline_cache_query_size() {
	ERR_FAIL_V_MSG(0, "Not implemented.");
}

Vector<uint8_t> RenderingDeviceDriverD3D12::pipeline_cache_serialize() {
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "Not implemented.");
}

/*******************/
/**** RENDERING ****/
/*******************/

// ----- SUBPASS -----

RDD::RenderPassID RenderingDeviceDriverD3D12::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	ERR_FAIL_COND_V_MSG(p_fragment_density_map_attachment.attachment != AttachmentReference::UNUSED, RenderPassID(), "Fragment density maps are not supported in D3D12.");

	// Pre-bookkeep.
	RenderPassInfo *pass_info = VersatileResource::allocate<RenderPassInfo>(resources_allocator);

	pass_info->attachments.resize(p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		pass_info->attachments[i] = p_attachments[i];
	}

	pass_info->subpasses.resize(p_subpasses.size());
	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		pass_info->subpasses[i] = p_subpasses[i];
	}

	pass_info->view_count = p_view_count;

	DXGI_FORMAT *formats = ALLOCA_ARRAY(DXGI_FORMAT, p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const D3D12Format &format = RD_TO_D3D12_FORMAT[p_attachments[i].format];
		if (format.dsv_format != DXGI_FORMAT_UNKNOWN) {
			formats[i] = format.dsv_format;
		} else {
			formats[i] = format.general_format;
		}
	}
	pass_info->max_supported_sample_count = _find_max_common_supported_sample_count(VectorView(formats, p_attachments.size()));

	return RenderPassID(pass_info);
}

void RenderingDeviceDriverD3D12::render_pass_free(RenderPassID p_render_pass) {
	RenderPassInfo *pass_info = (RenderPassInfo *)p_render_pass.id;
	VersatileResource::free(resources_allocator, pass_info);
}

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_attachment_clears) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;
	const FramebufferInfo *fb_info = (const FramebufferInfo *)p_framebuffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass == UINT32_MAX);

	auto _transition_subresources = [&](TextureInfo *p_texture_info, D3D12_RESOURCE_STATES p_states) {
		uint32_t planes = 1;
		if ((p_texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			planes = format_get_plane_count(p_texture_info->format);
		}
		for (uint32_t i = 0; i < p_texture_info->layers; i++) {
			for (uint32_t j = 0; j < p_texture_info->mipmaps; j++) {
				uint32_t subresource = D3D12CalcSubresource(
						p_texture_info->base_mip + j,
						p_texture_info->base_layer + i,
						0,
						p_texture_info->desc.MipLevels,
						p_texture_info->desc.ArraySize());

				_resource_transition_batch(cmd_buf_info, p_texture_info, subresource, planes, p_states);
			}
		}
	};

	if (fb_info->is_screen || !barrier_capabilities.enhanced_barriers_supported) {
		// Screen framebuffers must perform this transition even if enhanced barriers are supported.
		for (uint32_t i = 0; i < fb_info->attachments.size(); i++) {
			TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
			if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
				_transition_subresources(tex_info, D3D12_RESOURCE_STATE_RENDER_TARGET);
			} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
				// GodotNext: rd_readonly_depth (#301). Legacy barrier fallback respects read-only DSVs.
				_transition_subresources(tex_info, fb_info->depth_read_only ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE);
			} else {
				DEV_ASSERT(false);
			}
		}
		if (fb_info->vrs_attachment) {
			TextureInfo *tex_info = (TextureInfo *)fb_info->vrs_attachment.id;
			_transition_subresources(tex_info, D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->render_pass_state.region_rect = CD3DX12_RECT(
			p_rect.position.x,
			p_rect.position.y,
			p_rect.position.x + p_rect.size.x,
			p_rect.position.y + p_rect.size.y);
	cmd_buf_info->render_pass_state.region_is_all = (cmd_buf_info->render_pass_state.region_rect.left == 0 &&
			cmd_buf_info->render_pass_state.region_rect.top == 0 &&
			cmd_buf_info->render_pass_state.region_rect.right == fb_info->size.x &&
			cmd_buf_info->render_pass_state.region_rect.bottom == fb_info->size.y);

	cmd_buf_info->render_pass_state.attachment_layouts.resize(pass_info->attachments.size());

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		const Attachment &attachment = pass_info->attachments[i];

		for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : cmd_buf_info->render_pass_state.attachment_layouts[i].aspect_layouts) {
			aspect_layout.cur_layout = attachment.initial_layout;
			aspect_layout.expected_layout = attachment.initial_layout;
		}

		if (attachment.load_op == ATTACHMENT_LOAD_OP_DONT_CARE) {
			const TextureInfo *tex_info = (const TextureInfo *)fb_info->attachments[i].id;
			_discard_texture_subresources(tex_info, cmd_buf_info);
		}
	}

	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		static const D3D12_SHADING_RATE_COMBINER COMBINERS[D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT] = {
			D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
			D3D12_SHADING_RATE_COMBINER_OVERRIDE,
		};
		cmd_buf_info->cmd_list_5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, COMBINERS);
	}

	cmd_buf_info->render_pass_state.current_subpass = UINT32_MAX;
	cmd_buf_info->render_pass_state.fb_info = fb_info;
	cmd_buf_info->render_pass_state.pass_info = pass_info;
	command_next_render_subpass(p_cmd_buffer, p_cmd_buffer_type);

	AttachmentClear *clears = ALLOCA_ARRAY(AttachmentClear, pass_info->attachments.size());
	uint32_t num_clears = 0;

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
		if (!tex_info) {
			continue;
		}

		AttachmentClear clear;
		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			if (pass_info->attachments[i].load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_COLOR_BIT);
				clear.color_attachment = i;
			}
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			if (pass_info->attachments[i].load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_DEPTH_BIT);
			}
			if (pass_info->attachments[i].stencil_load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_STENCIL_BIT);
			}
		}
		if (!clear.aspect.is_empty()) {
			clear.value = p_attachment_clears[i];
			clears[num_clears] = clear;
			num_clears++;
		}
	}

	if (num_clears) {
		command_render_clear_attachments(p_cmd_buffer, VectorView(clears, num_clears), VectorView(p_rect));
	}
}

// Subpass dependencies cannot be specified by the end user, and by default they are very aggressive.
// We can be more lenient by just looking at the texture layout and specifying appropriate access and stage bits.

// We specify full barrier for layouts we don't expect to see as fallback.
static const BitField<RDD::BarrierAccessBits> RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[RDD::TEXTURE_LAYOUT_MAX] = {
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_UNDEFINED
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_GENERAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_STORAGE_OPTIMAL
	RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, // TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	// GodotNext: rd_readonly_depth (#301). Depth/stencil input attachments also use this layout in
	// multi-subpass render passes, so include SHADER_READ / FRAGMENT_SHADER alongside depth test.
	RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | RDD::BARRIER_ACCESS_SHADER_READ_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
	RDD::BARRIER_ACCESS_SHADER_READ_BIT, // TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_COPY_SRC_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_COPY_DST_OPTIMAL
	RDD::BARRIER_ACCESS_RESOLVE_READ_BIT, // TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL
	RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT, // TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT // TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL
};

// We specify all commands for layouts we don't expect to see as fallback.
static const BitField<RDD::PipelineStageBits> RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[RDD::TEXTURE_LAYOUT_MAX] = {
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_UNDEFINED
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_GENERAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_STORAGE_OPTIMAL
	RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, // TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	// GodotNext: rd_readonly_depth (#301).
	RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
	RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT, // TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_COPY_SRC_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_COPY_DST_OPTIMAL
	RDD::PIPELINE_STAGE_RESOLVE_BIT, // TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL
	RDD::PIPELINE_STAGE_RESOLVE_BIT, // TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT // TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL
};

void RenderingDeviceDriverD3D12::_render_pass_enhanced_barriers_flush(CommandBufferID p_cmd_buffer) {
	if (!barrier_capabilities.enhanced_barriers_supported) {
		return;
	}

	BitField<PipelineStageBits> src_stages = {};
	BitField<PipelineStageBits> dst_stages = {};

	thread_local LocalVector<TextureBarrier> texture_barriers;
	texture_barriers.clear();

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	for (uint32_t i = 0; i < cmd_buf_info->render_pass_state.attachment_layouts.size(); i++) {
		RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[i];
		TextureID tex = cmd_buf_info->render_pass_state.fb_info->attachments[i];
		TextureInfo *tex_info = (TextureInfo *)tex.id;

		for (uint32_t j = 0; j < TEXTURE_ASPECT_MAX; j++) {
			RenderPassState::AttachmentLayout::AspectLayout &aspect_layout = attachment_layout.aspect_layouts[j];

			if (aspect_layout.cur_layout != aspect_layout.expected_layout) {
				src_stages = src_stages | RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[aspect_layout.cur_layout];
				dst_stages = dst_stages | RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[aspect_layout.expected_layout];

				TextureBarrier texture_barrier;
				texture_barrier.texture = tex;
				texture_barrier.src_access = RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[aspect_layout.cur_layout];
				texture_barrier.dst_access = RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[aspect_layout.expected_layout];
				texture_barrier.prev_layout = aspect_layout.cur_layout;
				texture_barrier.next_layout = aspect_layout.expected_layout;
				texture_barrier.subresources.aspect = (TextureAspectBits)(1 << j);
				texture_barrier.subresources.base_mipmap = tex_info->base_mip;
				texture_barrier.subresources.mipmap_count = tex_info->mipmaps;
				texture_barrier.subresources.base_layer = tex_info->base_layer;
				texture_barrier.subresources.layer_count = tex_info->layers;
				texture_barriers.push_back(texture_barrier);

				aspect_layout.cur_layout = aspect_layout.expected_layout;
			}
		}
	}

	if (!texture_barriers.is_empty()) {
		command_pipeline_barrier(p_cmd_buffer, src_stages, dst_stages, VectorView<MemoryAccessBarrier>(), VectorView<BufferBarrier>(), texture_barriers, VectorView<AccelerationStructureBarrier>());
	}
}

void RenderingDeviceDriverD3D12::_end_render_pass(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;
	const Subpass &subpass = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass];

	if (fb_info->is_screen) {
		// Screen framebuffers must transition back to present state when the render pass is finished.
		for (uint32_t i = 0; i < fb_info->attachments.size(); i++) {
			TextureInfo *src_tex_info = (TextureInfo *)(fb_info->attachments[i].id);
			uint32_t src_subresource = D3D12CalcSubresource(src_tex_info->base_mip, src_tex_info->base_layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());
			_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_PRESENT);
		}
	}

	struct Resolve {
		ID3D12Resource *src_res = nullptr;
		uint32_t src_subres = 0;
		ID3D12Resource *dst_res = nullptr;
		uint32_t dst_subres = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	};

	thread_local LocalVector<Resolve> resolves;
	resolves.clear();

	for (uint32_t i = 0; i < subpass.resolve_references.size(); i++) {
		uint32_t color_index = subpass.color_references[i].attachment;
		uint32_t resolve_index = subpass.resolve_references[i].attachment;
		DEV_ASSERT((color_index == AttachmentReference::UNUSED) == (resolve_index == AttachmentReference::UNUSED));
		if (color_index == AttachmentReference::UNUSED || !fb_info->attachments[color_index]) {
			continue;
		}

		TextureInfo *src_tex_info = (TextureInfo *)fb_info->attachments[color_index].id;
		TextureInfo *dst_tex_info = (TextureInfo *)fb_info->attachments[resolve_index].id;

		DEV_ASSERT(src_tex_info->mipmaps == dst_tex_info->mipmaps && src_tex_info->layers == dst_tex_info->layers);

		for (uint32_t mip = 0; mip < src_tex_info->mipmaps; mip++) {
			for (uint32_t layer = 0; layer < src_tex_info->layers; layer++) {
				uint32_t src_subresource = D3D12CalcSubresource(src_tex_info->base_mip + mip, src_tex_info->base_layer + layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());

				if (barrier_capabilities.enhanced_barriers_supported) {
					cmd_buf_info->render_pass_state.attachment_layouts[color_index].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL;
				} else {
					_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
				}

				uint32_t dst_subresource = D3D12CalcSubresource(dst_tex_info->base_mip + mip, dst_tex_info->base_layer + layer, 0, dst_tex_info->desc.MipLevels, dst_tex_info->desc.ArraySize());

				if (barrier_capabilities.enhanced_barriers_supported) {
					// This should have already been done when beginning the subpass.
					DEV_ASSERT(cmd_buf_info->render_pass_state.attachment_layouts[resolve_index].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout == TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL);
				} else {
					_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_DEST);
				}

				Resolve resolve = {};
				resolve.src_res = src_tex_info->resource;
				resolve.src_subres = src_subresource;
				resolve.dst_res = dst_tex_info->resource;
				resolve.dst_subres = dst_subresource;
				resolve.format = RD_TO_D3D12_FORMAT[src_tex_info->format].general_format;
				resolves.push_back(resolve);
			}
		}
	}

	_resource_transitions_flush(cmd_buf_info);

	// There can be enhanced barriers to flush only when we need to resolve textures.
	if (!resolves.is_empty()) {
		_render_pass_enhanced_barriers_flush(p_cmd_buffer);
	}

	for (const Resolve &resolve : resolves) {
		cmd_buf_info->cmd_list->ResolveSubresource(resolve.dst_res, resolve.dst_subres, resolve.src_res, resolve.src_subres, resolve.format);
	}
}

void RenderingDeviceDriverD3D12::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	_end_render_pass(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;

	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		cmd_buf_info->cmd_list_5->RSSetShadingRateImage(nullptr);
	}

	auto _transition_subresources = [&](TextureInfo *p_texture_info, D3D12_RESOURCE_STATES p_states) {
		uint32_t planes = 1;
		if ((p_texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			planes = format_get_plane_count(p_texture_info->format);
		}
		for (uint32_t i = 0; i < p_texture_info->layers; i++) {
			for (uint32_t j = 0; j < p_texture_info->mipmaps; j++) {
				uint32_t subresource = D3D12CalcSubresource(
						p_texture_info->base_mip + j,
						p_texture_info->base_layer + i,
						0,
						p_texture_info->desc.MipLevels,
						p_texture_info->desc.ArraySize());

				_resource_transition_batch(cmd_buf_info, p_texture_info, subresource, planes, p_states);
			}
		}
	};

	if (!barrier_capabilities.enhanced_barriers_supported) {
		for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
			if (pass_info->attachments[i].store_op == ATTACHMENT_STORE_OP_DONT_CARE) {
				TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
				if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
					_transition_subresources(tex_info, D3D12_RESOURCE_STATE_RENDER_TARGET);
				} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
					_transition_subresources(tex_info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				} else {
					DEV_ASSERT(false);
				}
			}
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		const Attachment &attachment = pass_info->attachments[i];

		for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : cmd_buf_info->render_pass_state.attachment_layouts[i].aspect_layouts) {
			aspect_layout.expected_layout = attachment.final_layout;
		}
	}

	_render_pass_enhanced_barriers_flush(p_cmd_buffer);

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		if (pass_info->attachments[i].store_op == ATTACHMENT_STORE_OP_DONT_CARE) {
			const TextureInfo *tex_info = (const TextureInfo *)fb_info->attachments[i].id;
			_discard_texture_subresources(tex_info, cmd_buf_info);
		}
	}

	cmd_buf_info->render_pass_state.current_subpass = UINT32_MAX;
}

void RenderingDeviceDriverD3D12::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	if (cmd_buf_info->render_pass_state.current_subpass == UINT32_MAX) {
		cmd_buf_info->render_pass_state.current_subpass = 0;
	} else {
		_end_render_pass(p_cmd_buffer);
		cmd_buf_info->render_pass_state.current_subpass++;
	}

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;
	const Subpass &subpass = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass];

	for (uint32_t i = 0; i < subpass.input_references.size(); i++) {
		const AttachmentReference &input_reference = subpass.input_references[i];
		uint32_t attachment = input_reference.attachment;

		if (attachment != AttachmentReference::UNUSED) {
			RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[attachment];

			// Vulkan cares about aspect bits only for input attachments.
			for (uint32_t j = 0; j < TEXTURE_ASPECT_MAX; j++) {
				if (input_reference.aspect & (1 << j)) {
					attachment_layout.aspect_layouts[j].expected_layout = input_reference.layout;
				}
			}
		}
	}

	D3D12_CPU_DESCRIPTOR_HANDLE *rtv_handles = ALLOCA_ARRAY(D3D12_CPU_DESCRIPTOR_HANDLE, subpass.color_references.size());
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const AttachmentReference &color_reference = subpass.color_references[i];
		uint32_t attachment = color_reference.attachment;
		if (attachment == AttachmentReference::UNUSED) {
			rtv_handles[i] = null_rtv_alloc.cpu_handle;
		} else {
			uint32_t rt_index = fb_info->attachments_handle_inds[attachment];
			rtv_handles[i] = get_cpu_handle(fb_info->rtv_alloc.cpu_handle, rt_index, rtv_descriptor_heap_pool.increment_size);

			cmd_buf_info->render_pass_state.attachment_layouts[attachment].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = color_reference.layout;
		}
	}

	D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle = {};
	{
		if (subpass.depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			uint32_t ds_index = fb_info->attachments_handle_inds[subpass.depth_stencil_reference.attachment];
			dsv_handle = get_cpu_handle(fb_info->dsv_alloc.cpu_handle, ds_index, dsv_descriptor_heap_pool.increment_size);

			RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[subpass.depth_stencil_reference.attachment];
			attachment_layout.aspect_layouts[TEXTURE_ASPECT_DEPTH].expected_layout = subpass.depth_stencil_reference.layout;
			attachment_layout.aspect_layouts[TEXTURE_ASPECT_STENCIL].expected_layout = subpass.depth_stencil_reference.layout;
		}
	}

	for (uint32_t i = 0; i < subpass.resolve_references.size(); i++) {
		const AttachmentReference &resolve_reference = subpass.resolve_references[i];
		uint32_t attachment = resolve_reference.attachment;

		if (attachment != AttachmentReference::UNUSED) {
			// Vulkan expects the layout to be in color attachment layout, but D3D12 wants resolve destination.
			DEV_ASSERT(resolve_reference.layout == TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			cmd_buf_info->render_pass_state.attachment_layouts[attachment].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL;
		}
	}

	_render_pass_enhanced_barriers_flush(p_cmd_buffer);

	cmd_buf_info->cmd_list->OMSetRenderTargets(subpass.color_references.size(), rtv_handles, false, dsv_handle.ptr ? &dsv_handle : nullptr);
}

void RenderingDeviceDriverD3D12::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;

	D3D12_VIEWPORT *d3d12_viewports = ALLOCA_ARRAY(D3D12_VIEWPORT, p_viewports.size());
	for (uint32_t i = 0; i < p_viewports.size(); i++) {
		d3d12_viewports[i] = CD3DX12_VIEWPORT(
				p_viewports[i].position.x,
				p_viewports[i].position.y,
				p_viewports[i].size.x,
				p_viewports[i].size.y);
	}

	cmd_buf_info->cmd_list->RSSetViewports(p_viewports.size(), d3d12_viewports);
}

void RenderingDeviceDriverD3D12::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;

	D3D12_RECT *d3d12_scissors = ALLOCA_ARRAY(D3D12_RECT, p_scissors.size());
	for (uint32_t i = 0; i < p_scissors.size(); i++) {
		d3d12_scissors[i] = CD3DX12_RECT(
				p_scissors[i].position.x,
				p_scissors[i].position.y,
				p_scissors[i].position.x + p_scissors[i].size.x,
				p_scissors[i].position.y + p_scissors[i].size.y);
	}

	cmd_buf_info->cmd_list->RSSetScissorRects(p_scissors.size(), d3d12_scissors);
}

void RenderingDeviceDriverD3D12::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);
	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;

	for (uint32_t i = 0; i < p_attachment_clears.size(); i++) {
		uint32_t attachment = UINT32_MAX;
		bool is_render_target = false;
		if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_COLOR_BIT)) {
			attachment = p_attachment_clears[i].color_attachment;
			is_render_target = true;
		} else {
			attachment = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass].depth_stencil_reference.attachment;
		}

		for (uint32_t j = 0; j < p_rects.size(); j++) {
			D3D12_RECT rect = CD3DX12_RECT(
					p_rects[j].position.x,
					p_rects[j].position.y,
					p_rects[j].position.x + p_rects[j].size.x,
					p_rects[j].position.y + p_rects[j].size.y);
			const bool rect_is_all = rect.left == 0 && rect.top == 0 && rect.right == fb_info->size.x && rect.bottom == fb_info->size.y;
			const D3D12_RECT *rect_ptr = rect_is_all ? nullptr : &rect;

			if (is_render_target) {
				uint32_t color_idx = fb_info->attachments_handle_inds[attachment];
				cmd_buf_info->cmd_list->ClearRenderTargetView(
						get_cpu_handle(fb_info->rtv_alloc.cpu_handle, color_idx, rtv_descriptor_heap_pool.increment_size),
						p_attachment_clears[i].value.color.as_float4_buffer(),
						rect_ptr ? 1 : 0,
						rect_ptr);
			} else {
				uint32_t depth_stencil_idx = fb_info->attachments_handle_inds[attachment];
				D3D12_CLEAR_FLAGS flags = {};
				if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_DEPTH_BIT)) {
					flags |= D3D12_CLEAR_FLAG_DEPTH;
				}
				if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_STENCIL_BIT)) {
					flags |= D3D12_CLEAR_FLAG_STENCIL;
				}
				cmd_buf_info->cmd_list->ClearDepthStencilView(
						get_cpu_handle(fb_info->dsv_alloc.cpu_handle, depth_stencil_idx, dsv_descriptor_heap_pool.increment_size),
						flags,
						p_attachment_clears[i].value.depth,
						p_attachment_clears[i].value.stencil,
						rect_ptr ? 1 : 0,
						rect_ptr);
			}
		}
	}
}

void RenderingDeviceDriverD3D12::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const PipelineInfo *pipeline_info = (const PipelineInfo *)p_pipeline.id;
	const ShaderInfo *shader_info_in = pipeline_info->shader_info;
	const RenderPipelineInfo &render_info = pipeline_info->render_info;

	if (cmd_buf_info->graphics_pso != pipeline_info->pso.Get()) {
		cmd_buf_info->cmd_list->SetPipelineState(pipeline_info->pso.Get());

		cmd_buf_info->graphics_pso = pipeline_info->pso.Get();
		cmd_buf_info->compute_pso = nullptr;

		cmd_buf_info->nir_graphics_runtime_data_root_param_idx = shader_info_in->nir_runtime_data_root_param_idx;
		cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
	}

	if (cmd_buf_info->graphics_root_signature_crc != shader_info_in->root_signature_crc) {
		cmd_buf_info->cmd_list->SetGraphicsRootSignature(shader_info_in->root_signature.Get());
		cmd_buf_info->graphics_root_signature_crc = shader_info_in->root_signature_crc;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.primitive_topology != render_info.dyn_params.primitive_topology)) {
		cmd_buf_info->cmd_list->IASetPrimitiveTopology(render_info.dyn_params.primitive_topology);
		cmd_buf_info->dyn_params.primitive_topology = render_info.dyn_params.primitive_topology;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.blend_constant != render_info.dyn_params.blend_constant)) {
		cmd_buf_info->cmd_list->OMSetBlendFactor(render_info.dyn_params.blend_constant.as_float4_buffer());
		cmd_buf_info->dyn_params.blend_constant = render_info.dyn_params.blend_constant;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.stencil_reference != render_info.dyn_params.stencil_reference)) {
		cmd_buf_info->cmd_list->OMSetStencilRef(render_info.dyn_params.stencil_reference);
		cmd_buf_info->dyn_params.stencil_reference = render_info.dyn_params.stencil_reference;
	}

	if (misc_features_support.depth_bounds_supported && (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.depth_bounds_min != render_info.dyn_params.depth_bounds_min) || (cmd_buf_info->dyn_params.depth_bounds_max != render_info.dyn_params.depth_bounds_max))) {
		cmd_buf_info->cmd_list_1->OMSetDepthBounds(render_info.dyn_params.depth_bounds_min, render_info.dyn_params.depth_bounds_max);
		cmd_buf_info->dyn_params.depth_bounds_min = render_info.dyn_params.depth_bounds_min;
		cmd_buf_info->dyn_params.depth_bounds_max = render_info.dyn_params.depth_bounds_max;
	}

	cmd_buf_info->pending_dyn_params = false;
	cmd_buf_info->render_pass_state.vf_info = render_info.vf_info;
}

void RenderingDeviceDriverD3D12::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	_command_check_descriptor_sets(p_cmd_buffer);

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	for (uint32_t i = 0u; i < p_set_count; ++i) {
		UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_sets[i].id;
		const ShaderInfo::UniformSet &uniform_set_shader_info = shader_info_in->sets[p_first_set_index + i];

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : uniform_set_info->dynamic_buffers) {
			uint32_t frame_index = p_dynamic_offsets & 0xF;
			p_dynamic_offsets >>= 4;

			const ShaderInfo::UniformBindingInfo &binding = uniform_set_shader_info.bindings[dynamic_buffer.binding];
			if (binding.root_param_idx != UINT_MAX) {
				D3D12_GPU_VIRTUAL_ADDRESS buffer_location = dynamic_buffer.info->gpu_virtual_address + (dynamic_buffer.info->size * frame_index);
				switch (binding.res_class) {
					case RES_CLASS_INVALID: {
					} break;
					case RES_CLASS_CBV: {
						cmd_buf_info->cmd_list->SetGraphicsRootConstantBufferView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_SRV: {
						cmd_buf_info->cmd_list->SetGraphicsRootShaderResourceView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_UAV: {
						cmd_buf_info->cmd_list->SetGraphicsRootUnorderedAccessView(binding.root_param_idx, buffer_location);
					} break;
				}
			}
		}

		if (uniform_set_shader_info.resource_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetGraphicsRootDescriptorTable(uniform_set_shader_info.resource_root_param_idx, uniform_set_info->resource_descriptor_heap_alloc.gpu_handle);
		}
		if (uniform_set_shader_info.sampler_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetGraphicsRootDescriptorTable(uniform_set_shader_info.sampler_root_param_idx, uniform_set_info->sampler_descriptor_heap_alloc->gpu_handle);
		}
	}
}

void RenderingDeviceDriverD3D12::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}
	_bind_vertex_buffers(cmd_buf_info);
	cmd_buf_info->cmd_list->DrawInstanced(p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}
	_bind_vertex_buffers(cmd_buf_info);
	cmd_buf_info->cmd_list->DrawIndexedInstanced(p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	// GodotNext: rd_indirect_count (#177). A signature with the stride the records were written with.
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, p_stride, p_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_draw_count, indirect_buf_info->resource, p_offset, nullptr, 0);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	BufferInfo *count_buf_info = (BufferInfo *)p_count_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transition_batch(cmd_buf_info, count_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	// GodotNext: rd_indirect_count (#177)
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, p_stride, p_max_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_max_draw_count, indirect_buf_info->resource, p_offset, count_buf_info->resource, p_count_buffer_offset);
}

void RenderingDeviceDriverD3D12::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	// GodotNext: rd_indirect_count (#177)
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, p_stride, p_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_draw_count, indirect_buf_info->resource, p_offset, nullptr, 0);
}

void RenderingDeviceDriverD3D12::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	BufferInfo *count_buf_info = (BufferInfo *)p_count_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transition_batch(cmd_buf_info, count_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	// GodotNext: rd_indirect_count (#177)
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, p_stride, p_max_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_max_draw_count, indirect_buf_info->resource, p_offset, count_buf_info->resource, p_count_buffer_offset);
}

// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122)
void RenderingDeviceDriverD3D12::command_render_draw_mesh_tasks(CommandBufferID p_cmd_buffer, uint32_t p_group_count_x, uint32_t p_group_count_y, uint32_t p_group_count_z) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL_MSG(cmd_buf_info->cmd_list_6.Get(), "DispatchMesh() needs ID3D12GraphicsCommandList6.");
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}
	if (cmd_buf_info->nir_graphics_runtime_data_root_param_idx != UINT32_MAX) {
		dxil_spirv_compute_runtime_data runtime_data = {};
		runtime_data.group_count_x = p_group_count_x;
		runtime_data.group_count_y = p_group_count_y;
		runtime_data.group_count_z = p_group_count_z;
		cmd_buf_info->cmd_list->SetGraphicsRoot32BitConstants(cmd_buf_info->nir_graphics_runtime_data_root_param_idx, sizeof(dxil_spirv_compute_runtime_data) / sizeof(uint32_t), &runtime_data, 0);
	}
	cmd_buf_info->cmd_list_6->DispatchMesh(p_group_count_x, p_group_count_y, p_group_count_z);
}

// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). The records hold only the group counts, so these draws do
// not set the NIR runtime data (gl_NumWorkGroups): its root constants are undefined here (a root signature change
// resets them, and a pipeline drawn only indirectly never sets them). The class reference says task and mesh shaders
// drawn this way must not read gl_NumWorkGroups.
void RenderingDeviceDriverD3D12::command_render_draw_mesh_tasks_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH, p_stride, p_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_draw_count, indirect_buf_info->resource, p_offset, nullptr, 0);
}

// GodotNext: rd_mesh_shaders (#178)
void RenderingDeviceDriverD3D12::command_render_draw_mesh_tasks_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	BufferInfo *count_buf_info = (BufferInfo *)p_count_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transition_batch(cmd_buf_info, count_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH, p_stride, p_max_draw_count);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, p_max_draw_count, indirect_buf_info->resource, p_offset, count_buf_info->resource, p_count_buffer_offset);
}

void RenderingDeviceDriverD3D12::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	// Vertex buffer views are set deferredly, to be sure we already know the strides by then,
	// which is only true once the pipeline has been bound. Otherwise, we'd need that the pipeline
	// is always bound first, which would be not kind of us. [[DEFERRED_VERTEX_BUFFERS]]
	DEV_ASSERT(p_binding_count <= ARRAY_SIZE(cmd_buf_info->render_pass_state.vertex_buffer_views));
	for (uint32_t i = 0; i < p_binding_count; i++) {
		BufferInfo *buffer_info = (BufferInfo *)p_buffers[i].id;

		uint32_t dynamic_offset = 0;
		if (buffer_info->is_dynamic()) {
			uint64_t buffer_frame_idx = p_dynamic_offsets & 0x3; // Assuming max 4 frames.
			p_dynamic_offsets >>= 2;
			dynamic_offset = buffer_frame_idx * buffer_info->size;
		}

		cmd_buf_info->render_pass_state.vertex_buffer_views[i] = {};
		cmd_buf_info->render_pass_state.vertex_buffer_views[i].BufferLocation = buffer_info->gpu_virtual_address + dynamic_offset + p_offsets[i];
		cmd_buf_info->render_pass_state.vertex_buffer_views[i].SizeInBytes = buffer_info->size - p_offsets[i];
		if (!barrier_capabilities.enhanced_barriers_supported) {
			_resource_transition_batch(cmd_buf_info, buffer_info, 0, 1, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		}
	}

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->render_pass_state.vertex_buffer_count = p_binding_count;
}

void RenderingDeviceDriverD3D12::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buffer_info = (BufferInfo *)p_buffer.id;

	D3D12_INDEX_BUFFER_VIEW d3d12_ib_view = {};
	d3d12_ib_view.BufferLocation = buffer_info->gpu_virtual_address + p_offset;
	d3d12_ib_view.SizeInBytes = buffer_info->size - p_offset;
	d3d12_ib_view.Format = p_format == INDEX_BUFFER_FORMAT_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buffer_info, 0, 1, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->IASetIndexBuffer(&d3d12_ib_view);
}

// [[DEFERRED_VERTEX_BUFFERS]]
void RenderingDeviceDriverD3D12::_bind_vertex_buffers(CommandBufferInfo *p_cmd_buf_info) {
	RenderPassState &render_pass_state = p_cmd_buf_info->render_pass_state;
	if (render_pass_state.vertex_buffer_count && render_pass_state.vf_info) {
		for (uint32_t i = 0; i < render_pass_state.vertex_buffer_count; i++) {
			render_pass_state.vertex_buffer_views[i].StrideInBytes = render_pass_state.vf_info->vertex_buffer_strides[i];
		}
		p_cmd_buf_info->cmd_list->IASetVertexBuffers(0, render_pass_state.vertex_buffer_count, render_pass_state.vertex_buffer_views);
		render_pass_state.vertex_buffer_count = 0;
	}
}

void RenderingDeviceDriverD3D12::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	cmd_buf_info->cmd_list->OMSetBlendFactor(p_constants.as_float4_buffer());
}

void RenderingDeviceDriverD3D12::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	if (!Math::is_equal_approx(p_width, 1.0f)) {
		ERR_FAIL_MSG("Setting line widths other than 1.0 is not supported by the Direct3D 12 rendering driver.");
	}
}

// ----- PIPELINE -----

static const D3D12_PRIMITIVE_TOPOLOGY_TYPE RD_PRIMITIVE_TO_D3D12_TOPOLOGY_TYPE[RDD::RENDER_PRIMITIVE_MAX] = {
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH,
};

static const D3D12_PRIMITIVE_TOPOLOGY RD_PRIMITIVE_TO_D3D12_TOPOLOGY[RDD::RENDER_PRIMITIVE_MAX] = {
	D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
	D3D_PRIMITIVE_TOPOLOGY_LINELIST,
	D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST,
};

static const D3D12_CULL_MODE RD_POLYGON_CULL_TO_D3D12_CULL_MODE[RDD::POLYGON_CULL_MAX] = {
	D3D12_CULL_MODE_NONE,
	D3D12_CULL_MODE_FRONT,
	D3D12_CULL_MODE_BACK,
};

static const D3D12_STENCIL_OP RD_TO_D3D12_STENCIL_OP[RDD::STENCIL_OP_MAX] = {
	D3D12_STENCIL_OP_KEEP,
	D3D12_STENCIL_OP_ZERO,
	D3D12_STENCIL_OP_REPLACE,
	D3D12_STENCIL_OP_INCR_SAT,
	D3D12_STENCIL_OP_DECR_SAT,
	D3D12_STENCIL_OP_INVERT,
	D3D12_STENCIL_OP_INCR,
	D3D12_STENCIL_OP_DECR,
};

static const D3D12_LOGIC_OP RD_TO_D3D12_LOGIC_OP[RDD::LOGIC_OP_MAX] = {
	D3D12_LOGIC_OP_CLEAR,
	D3D12_LOGIC_OP_AND,
	D3D12_LOGIC_OP_AND_REVERSE,
	D3D12_LOGIC_OP_COPY,
	D3D12_LOGIC_OP_AND_INVERTED,
	D3D12_LOGIC_OP_NOOP,
	D3D12_LOGIC_OP_XOR,
	D3D12_LOGIC_OP_OR,
	D3D12_LOGIC_OP_NOR,
	D3D12_LOGIC_OP_EQUIV,
	D3D12_LOGIC_OP_INVERT,
	D3D12_LOGIC_OP_OR_REVERSE,
	D3D12_LOGIC_OP_COPY_INVERTED,
	D3D12_LOGIC_OP_OR_INVERTED,
	D3D12_LOGIC_OP_NAND,
	D3D12_LOGIC_OP_SET,
};

static const D3D12_BLEND RD_TO_D3D12_BLEND_FACTOR[RDD::BLEND_FACTOR_MAX] = {
	D3D12_BLEND_ZERO,
	D3D12_BLEND_ONE,
	D3D12_BLEND_SRC_COLOR,
	D3D12_BLEND_INV_SRC_COLOR,
	D3D12_BLEND_DEST_COLOR,
	D3D12_BLEND_INV_DEST_COLOR,
	D3D12_BLEND_SRC_ALPHA,
	D3D12_BLEND_INV_SRC_ALPHA,
	D3D12_BLEND_DEST_ALPHA,
	D3D12_BLEND_INV_DEST_ALPHA,
	D3D12_BLEND_BLEND_FACTOR,
	D3D12_BLEND_INV_BLEND_FACTOR,
	D3D12_BLEND_BLEND_FACTOR,
	D3D12_BLEND_INV_BLEND_FACTOR,
	D3D12_BLEND_SRC_ALPHA_SAT,
	D3D12_BLEND_SRC1_COLOR,
	D3D12_BLEND_INV_SRC1_COLOR,
	D3D12_BLEND_SRC1_ALPHA,
	D3D12_BLEND_INV_SRC1_ALPHA,
};

static const D3D12_BLEND_OP RD_TO_D3D12_BLEND_OP[RDD::BLEND_OP_MAX] = {
	D3D12_BLEND_OP_ADD,
	D3D12_BLEND_OP_SUBTRACT,
	D3D12_BLEND_OP_REV_SUBTRACT,
	D3D12_BLEND_OP_MIN,
	D3D12_BLEND_OP_MAX,
};

RDD::PipelineID RenderingDeviceDriverD3D12::render_pipeline_create(
		ShaderID p_shader,
		VertexFormatID p_vertex_format,
		RenderPrimitive p_render_primitive,
		PipelineRasterizationState p_rasterization_state,
		PipelineMultisampleState p_multisample_state,
		PipelineDepthStencilState p_depth_stencil_state,
		PipelineColorBlendState p_blend_state,
		VectorView<int32_t> p_color_attachments,
		BitField<PipelineDynamicStateFlags> p_dynamic_state,
		RenderPassID p_render_pass,
		uint32_t p_render_subpass,
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	CD3DX12_PIPELINE_STATE_STREAM1 pipeline_desc = {};

	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;
	RenderPipelineInfo render_info;

	// Attachments.
	{
		const Subpass &subpass = pass_info->subpasses[p_render_subpass];

		for (uint32_t i = 0; i < ARRAY_SIZE((&pipeline_desc.RTVFormats)->RTFormats); i++) {
			(&pipeline_desc.RTVFormats)->RTFormats[i] = DXGI_FORMAT_UNKNOWN;
		}

		for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
			const AttachmentReference &ref = subpass.color_references[i];
			if (ref.attachment != AttachmentReference::UNUSED) {
				const Attachment &attachment = pass_info->attachments[ref.attachment];
				DEV_ASSERT((&pipeline_desc.RTVFormats)->RTFormats[i] == DXGI_FORMAT_UNKNOWN);
				(&pipeline_desc.RTVFormats)->RTFormats[i] = RD_TO_D3D12_FORMAT[attachment.format].general_format;
			}
		}
		(&pipeline_desc.RTVFormats)->NumRenderTargets = p_color_attachments.size();

		if (subpass.depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			const Attachment &attachment = pass_info->attachments[subpass.depth_stencil_reference.attachment];
			pipeline_desc.DSVFormat = RD_TO_D3D12_FORMAT[attachment.format].dsv_format;
		} else {
			pipeline_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
		}
	}

	// Vertex.
	if (p_vertex_format) {
		const VertexFormatInfo *vf_info = (const VertexFormatInfo *)p_vertex_format.id;
		(&pipeline_desc.InputLayout)->pInputElementDescs = vf_info->input_elem_descs.ptr();
		(&pipeline_desc.InputLayout)->NumElements = vf_info->input_elem_descs.size();
		render_info.vf_info = vf_info;
	}

	// Input assembly & tessellation.

	pipeline_desc.PrimitiveTopologyType = RD_PRIMITIVE_TO_D3D12_TOPOLOGY_TYPE[p_render_primitive];
	if (p_render_primitive == RENDER_PRIMITIVE_TESSELATION_PATCH) {
		// Is there any way to get the true point count limit?
		ERR_FAIL_COND_V(p_rasterization_state.patch_control_points < 1 || p_rasterization_state.patch_control_points > 32, PipelineID());
		render_info.dyn_params.primitive_topology = (D3D12_PRIMITIVE_TOPOLOGY)((int)D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + p_rasterization_state.patch_control_points);
	} else {
		render_info.dyn_params.primitive_topology = RD_PRIMITIVE_TO_D3D12_TOPOLOGY[p_render_primitive];
	}
	if (p_render_primitive == RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX) {
		// TODO: This is right for 16-bit indices; for 32-bit there's a different enum value to set, but we don't know at this point.
		pipeline_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
	} else {
		pipeline_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
	}

	// Rasterization.
	(&pipeline_desc.RasterizerState)->DepthClipEnable = !p_rasterization_state.enable_depth_clamp;
	// In D3D12, discard can be supported with some extra effort (empty pixel shader + disable depth/stencil test); that said, unsupported by now.
	ERR_FAIL_COND_V(p_rasterization_state.discard_primitives, PipelineID());
	(&pipeline_desc.RasterizerState)->FillMode = p_rasterization_state.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
	(&pipeline_desc.RasterizerState)->CullMode = RD_POLYGON_CULL_TO_D3D12_CULL_MODE[p_rasterization_state.cull_mode];
	(&pipeline_desc.RasterizerState)->FrontCounterClockwise = p_rasterization_state.front_face == POLYGON_FRONT_FACE_COUNTER_CLOCKWISE;
	// In D3D12, there's still a point in setting up depth bias with no depth buffer, but just zeroing (disabling) it all in such case is closer to Vulkan.
	if (p_rasterization_state.depth_bias_enabled && pipeline_desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
		(&pipeline_desc.RasterizerState)->DepthBias = p_rasterization_state.depth_bias_constant_factor;
		(&pipeline_desc.RasterizerState)->DepthBiasClamp = p_rasterization_state.depth_bias_clamp;
		(&pipeline_desc.RasterizerState)->SlopeScaledDepthBias = p_rasterization_state.depth_bias_slope_factor;
		(&pipeline_desc.RasterizerState)->DepthBias = 0;
		(&pipeline_desc.RasterizerState)->DepthBiasClamp = 0.0f;
		(&pipeline_desc.RasterizerState)->SlopeScaledDepthBias = 0.0f;
	}
	(&pipeline_desc.RasterizerState)->ForcedSampleCount = 0;
	(&pipeline_desc.RasterizerState)->ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
	(&pipeline_desc.RasterizerState)->MultisampleEnable = TEXTURE_SAMPLES_COUNT[p_multisample_state.sample_count] != 1;

	// In D3D12, there's no line width.
	ERR_FAIL_COND_V(!Math::is_equal_approx(p_rasterization_state.line_width, 1.0f), PipelineID());

	// Multisample.
	ERR_FAIL_COND_V(p_multisample_state.enable_sample_shading, PipelineID()); // How one enables this in D3D12?
	if ((&pipeline_desc.RTVFormats)->NumRenderTargets || pipeline_desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
		uint32_t sample_count = MIN(
				pass_info->max_supported_sample_count,
				TEXTURE_SAMPLES_COUNT[p_multisample_state.sample_count]);
		(&pipeline_desc.SampleDesc)->Count = sample_count;
	} else {
		(&pipeline_desc.SampleDesc)->Count = 1;
	}
	if ((&pipeline_desc.SampleDesc)->Count > 1) {
		(&pipeline_desc.SampleDesc)->Quality = DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN;
	} else {
		(&pipeline_desc.SampleDesc)->Quality = 0;
	}
	if (p_multisample_state.sample_mask.size()) {
		for (int i = 1; i < p_multisample_state.sample_mask.size(); i++) {
			// In D3D12 there's a single sample mask for every pixel.
			ERR_FAIL_COND_V(p_multisample_state.sample_mask[i] != p_multisample_state.sample_mask[0], PipelineID());
		}
		pipeline_desc.SampleMask = p_multisample_state.sample_mask[0];
	} else {
		pipeline_desc.SampleMask = 0xffffffff;
	}

	// Depth stencil.

	if (pipeline_desc.DSVFormat == DXGI_FORMAT_UNKNOWN) {
		(&pipeline_desc.DepthStencilState)->DepthEnable = false;
		(&pipeline_desc.DepthStencilState)->StencilEnable = false;
	} else {
		(&pipeline_desc.DepthStencilState)->DepthEnable = p_depth_stencil_state.enable_depth_test;
		(&pipeline_desc.DepthStencilState)->DepthWriteMask = p_depth_stencil_state.enable_depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		(&pipeline_desc.DepthStencilState)->DepthFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.depth_compare_operator];
		(&pipeline_desc.DepthStencilState)->DepthBoundsTestEnable = p_depth_stencil_state.enable_depth_range;
		(&pipeline_desc.DepthStencilState)->StencilEnable = p_depth_stencil_state.enable_stencil;

		// In D3D12 some elements can't be different across front and back.
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.compare_mask != p_depth_stencil_state.back_op.compare_mask, PipelineID());
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.write_mask != p_depth_stencil_state.back_op.write_mask, PipelineID());
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.reference != p_depth_stencil_state.back_op.reference, PipelineID());
		(&pipeline_desc.DepthStencilState)->StencilReadMask = p_depth_stencil_state.front_op.compare_mask;
		(&pipeline_desc.DepthStencilState)->StencilWriteMask = p_depth_stencil_state.front_op.write_mask;

		(&pipeline_desc.DepthStencilState)->FrontFace.StencilFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.fail];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilPassOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.pass];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilDepthFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.depth_fail];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.front_op.compare];

		(&pipeline_desc.DepthStencilState)->BackFace.StencilFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.fail];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilPassOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.pass];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilDepthFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.depth_fail];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.back_op.compare];

		if (misc_features_support.depth_bounds_supported) {
			render_info.dyn_params.depth_bounds_min = p_depth_stencil_state.enable_depth_range ? p_depth_stencil_state.depth_range_min : 0.0f;
			render_info.dyn_params.depth_bounds_max = p_depth_stencil_state.enable_depth_range ? p_depth_stencil_state.depth_range_max : 1.0f;
		} else {
			if (p_depth_stencil_state.enable_depth_range) {
				WARN_PRINT_ONCE("Depth bounds test is not supported by the GPU driver.");
			}
		}

		render_info.dyn_params.stencil_reference = p_depth_stencil_state.front_op.reference;
	}

	// Blend states.
	(&pipeline_desc.BlendState)->AlphaToCoverageEnable = p_multisample_state.enable_alpha_to_coverage;
	{
		bool all_attachments_same_blend = true;
		for (int i = 0; i < p_blend_state.attachments.size(); i++) {
			const PipelineColorBlendState::Attachment &bs = p_blend_state.attachments[i];
			D3D12_RENDER_TARGET_BLEND_DESC &bd = (&pipeline_desc.BlendState)->RenderTarget[i];

			bd.BlendEnable = bs.enable_blend;
			bd.LogicOpEnable = p_blend_state.enable_logic_op;
			bd.LogicOp = RD_TO_D3D12_LOGIC_OP[p_blend_state.logic_op];

			bd.SrcBlend = RD_TO_D3D12_BLEND_FACTOR[bs.src_color_blend_factor];
			bd.DestBlend = RD_TO_D3D12_BLEND_FACTOR[bs.dst_color_blend_factor];
			bd.BlendOp = RD_TO_D3D12_BLEND_OP[bs.color_blend_op];

			bd.SrcBlendAlpha = RD_TO_D3D12_BLEND_FACTOR[bs.src_alpha_blend_factor];
			bd.DestBlendAlpha = RD_TO_D3D12_BLEND_FACTOR[bs.dst_alpha_blend_factor];
			bd.BlendOpAlpha = RD_TO_D3D12_BLEND_OP[bs.alpha_blend_op];

			bd.RenderTargetWriteMask = 0;
			if (bs.write_r) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_RED;
			}
			if (bs.write_g) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_GREEN;
			}
			if (bs.write_b) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_BLUE;
			}
			if (bs.write_a) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
			}

			if (i > 0 && all_attachments_same_blend) {
				all_attachments_same_blend = memcmp(&(&pipeline_desc.BlendState)->RenderTarget[i], &(&pipeline_desc.BlendState)->RenderTarget[0], sizeof(D3D12_RENDER_TARGET_BLEND_DESC)) == 0;
			}
		}

		// Per D3D12 docs, if logic op used, independent blending is not supported.
		ERR_FAIL_COND_V(p_blend_state.enable_logic_op && !all_attachments_same_blend, PipelineID());

		(&pipeline_desc.BlendState)->IndependentBlendEnable = !all_attachments_same_blend;
	}

	render_info.dyn_params.blend_constant = p_blend_state.blend_constant;

	// Multiview
	// We are using render target slices for each view.
	const D3D12_VIEW_INSTANCE_LOCATION viewInstanceLocations[D3D12_MAX_VIEW_INSTANCE_COUNT] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 } };
	if (pass_info->view_count > 1) {
		(&pipeline_desc.ViewInstancingDesc)->ViewInstanceCount = pass_info->view_count;
		(&pipeline_desc.ViewInstancingDesc)->Flags = D3D12_VIEW_INSTANCING_FLAG_NONE;
		(&pipeline_desc.ViewInstancingDesc)->pViewInstanceLocations = viewInstanceLocations;
	}

	// Stages bytecodes + specialization constants.

	pipeline_desc.pRootSignature = shader_info_in->root_signature.Get();

	HashMap<ShaderStage, Vector<uint8_t>> final_stages_bytecode;
	bool ok = _shader_apply_specialization_constants(shader_info_in, p_specialization_constants, final_stages_bytecode);
	ERR_FAIL_COND_V(!ok, PipelineID());

	// GodotNext: rd_mesh_shaders (#178). Amplification and mesh shaders take the vertex shader's place.
	const bool mesh_pipeline = final_stages_bytecode.has(SHADER_STAGE_MESH);
	if (!mesh_pipeline) {
		pipeline_desc.VS = D3D12_SHADER_BYTECODE{
			final_stages_bytecode[SHADER_STAGE_VERTEX].ptr(),
			(SIZE_T)final_stages_bytecode[SHADER_STAGE_VERTEX].size()
		};
	}
	pipeline_desc.PS = D3D12_SHADER_BYTECODE{
		final_stages_bytecode[SHADER_STAGE_FRAGMENT].ptr(),
		(SIZE_T)final_stages_bytecode[SHADER_STAGE_FRAGMENT].size()
	};

	ComPtr<ID3D12Device2> device_2;
	device->QueryInterface(device_2.GetAddressOf());
	ComPtr<ID3D12PipelineState> pso;
	HRESULT res = E_FAIL;
	if (mesh_pipeline) {
		// GodotNext: rd_mesh_shaders (#178). A stream with the AS and MS subobjects and the same states, without an
		// input layout or vertex shader.
		ERR_FAIL_COND_V_MSG(!device_2, PipelineID(), "Mesh shader pipelines need ID3D12Device2.");
		CD3DX12_PIPELINE_STATE_STREAM2 mesh_desc;
		mesh_desc.Flags = pipeline_desc.Flags;
		mesh_desc.NodeMask = pipeline_desc.NodeMask;
		mesh_desc.pRootSignature = pipeline_desc.pRootSignature;
		mesh_desc.PrimitiveTopologyType = pipeline_desc.PrimitiveTopologyType;
		mesh_desc.PS = pipeline_desc.PS;
		if (final_stages_bytecode.has(SHADER_STAGE_TASK)) {
			const Vector<uint8_t> &task_bytecode = final_stages_bytecode[SHADER_STAGE_TASK];
			mesh_desc.AS = D3D12_SHADER_BYTECODE{ task_bytecode.ptr(), (SIZE_T)task_bytecode.size() };
		}
		const Vector<uint8_t> &mesh_bytecode = final_stages_bytecode[SHADER_STAGE_MESH];
		mesh_desc.MS = D3D12_SHADER_BYTECODE{ mesh_bytecode.ptr(), (SIZE_T)mesh_bytecode.size() };
		mesh_desc.BlendState = pipeline_desc.BlendState;
		mesh_desc.DepthStencilState = pipeline_desc.DepthStencilState;
		mesh_desc.DSVFormat = pipeline_desc.DSVFormat;
		mesh_desc.RasterizerState = pipeline_desc.RasterizerState;
		mesh_desc.RTVFormats = pipeline_desc.RTVFormats;
		mesh_desc.SampleDesc = pipeline_desc.SampleDesc;
		mesh_desc.SampleMask = pipeline_desc.SampleMask;
		mesh_desc.CachedPSO = pipeline_desc.CachedPSO;
		mesh_desc.ViewInstancingDesc = pipeline_desc.ViewInstancingDesc;
		D3D12_PIPELINE_STATE_STREAM_DESC pssd = {};
		pssd.pPipelineStateSubobjectStream = &mesh_desc;
		pssd.SizeInBytes = sizeof(mesh_desc);
		res = device_2->CreatePipelineState(&pssd, IID_PPV_ARGS(pso.GetAddressOf()));
	} else if (device_2) {
		D3D12_PIPELINE_STATE_STREAM_DESC pssd = {};
		pssd.pPipelineStateSubobjectStream = &pipeline_desc;
		pssd.SizeInBytes = sizeof(pipeline_desc);
		res = device_2->CreatePipelineState(&pssd, IID_PPV_ARGS(pso.GetAddressOf()));
	} else {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = pipeline_desc.GraphicsDescV0();
		res = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), PipelineID(), "Create(Graphics)PipelineState failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	PipelineInfo *pipeline_info = memnew(PipelineInfo);
	pipeline_info->pso = pso;
	pipeline_info->shader_info = shader_info_in;
	pipeline_info->render_info = render_info;

	return PipelineID(pipeline_info);
}

/*****************/
/**** COMPUTE ****/
/*****************/

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const PipelineInfo *pipeline_info = (const PipelineInfo *)p_pipeline.id;
	const ShaderInfo *shader_info_in = pipeline_info->shader_info;

	if (cmd_buf_info->compute_pso != pipeline_info->pso.Get()) {
		cmd_buf_info->cmd_list->SetPipelineState(pipeline_info->pso.Get());

		cmd_buf_info->compute_pso = pipeline_info->pso.Get();
		cmd_buf_info->graphics_pso = nullptr;

		cmd_buf_info->nir_compute_runtime_data_root_param_idx = shader_info_in->nir_runtime_data_root_param_idx;
		cmd_buf_info->nir_graphics_runtime_data_root_param_idx = UINT32_MAX;
	}

	if (cmd_buf_info->compute_root_signature_crc != shader_info_in->root_signature_crc) {
		cmd_buf_info->cmd_list->SetComputeRootSignature(shader_info_in->root_signature.Get());
		cmd_buf_info->compute_root_signature_crc = shader_info_in->root_signature_crc;
	}
}

void RenderingDeviceDriverD3D12::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	_command_check_descriptor_sets(p_cmd_buffer);

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	for (uint32_t i = 0u; i < p_set_count; ++i) {
		UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_sets[i].id;
		const ShaderInfo::UniformSet &uniform_set_shader_info = shader_info_in->sets[p_first_set_index + i];

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : uniform_set_info->dynamic_buffers) {
			uint32_t frame_index = p_dynamic_offsets & 0xF;
			p_dynamic_offsets >>= 4;

			const ShaderInfo::UniformBindingInfo &binding = uniform_set_shader_info.bindings[dynamic_buffer.binding];
			if (binding.root_param_idx != UINT_MAX) {
				D3D12_GPU_VIRTUAL_ADDRESS buffer_location = dynamic_buffer.info->gpu_virtual_address + (dynamic_buffer.info->size * frame_index);
				switch (binding.res_class) {
					case RES_CLASS_INVALID: {
					} break;
					case RES_CLASS_CBV: {
						cmd_buf_info->cmd_list->SetComputeRootConstantBufferView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_SRV: {
						cmd_buf_info->cmd_list->SetComputeRootShaderResourceView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_UAV: {
						cmd_buf_info->cmd_list->SetComputeRootUnorderedAccessView(binding.root_param_idx, buffer_location);
					} break;
				}
			}
		}

		if (uniform_set_shader_info.resource_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetComputeRootDescriptorTable(uniform_set_shader_info.resource_root_param_idx, uniform_set_info->resource_descriptor_heap_alloc.gpu_handle);
		}
		if (uniform_set_shader_info.sampler_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetComputeRootDescriptorTable(uniform_set_shader_info.sampler_root_param_idx, uniform_set_info->sampler_descriptor_heap_alloc->gpu_handle);
		}
	}
}

void RenderingDeviceDriverD3D12::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}

	if (cmd_buf_info->nir_compute_runtime_data_root_param_idx != UINT32_MAX) {
		dxil_spirv_compute_runtime_data runtime_data = {};
		runtime_data.group_count_x = p_x_groups;
		runtime_data.group_count_y = p_y_groups;
		runtime_data.group_count_z = p_z_groups;
		cmd_buf_info->cmd_list->SetComputeRoot32BitConstants(cmd_buf_info->nir_compute_runtime_data_root_param_idx, sizeof(dxil_spirv_compute_runtime_data) / sizeof(uint32_t), &runtime_data, 0);
	}

	cmd_buf_info->cmd_list->Dispatch(p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverD3D12::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	// GodotNext: rd_indirect_count (#177)
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, 0, 1);
	ERR_FAIL_NULL(signature);
	cmd_buf_info->cmd_list->ExecuteIndirect(signature, 1, indirect_buf_info->resource, p_offset, nullptr, 0);
}

// ----- PIPELINE -----

RDD::PipelineID RenderingDeviceDriverD3D12::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	CD3DX12_PIPELINE_STATE_STREAM pipeline_desc = {};

	// Stages bytecodes + specialization constants.

	pipeline_desc.pRootSignature = shader_info_in->root_signature.Get();

	HashMap<ShaderStage, Vector<uint8_t>> final_stages_bytecode;
	bool ok = _shader_apply_specialization_constants(shader_info_in, p_specialization_constants, final_stages_bytecode);
	ERR_FAIL_COND_V(!ok, PipelineID());

	pipeline_desc.CS = D3D12_SHADER_BYTECODE{
		final_stages_bytecode[SHADER_STAGE_COMPUTE].ptr(),
		(SIZE_T)final_stages_bytecode[SHADER_STAGE_COMPUTE].size()
	};

	ComPtr<ID3D12Device2> device_2;
	device->QueryInterface(device_2.GetAddressOf());
	ComPtr<ID3D12PipelineState> pso;
	HRESULT res = E_FAIL;
	if (device_2) {
		D3D12_PIPELINE_STATE_STREAM_DESC pssd = {};
		pssd.pPipelineStateSubobjectStream = &pipeline_desc;
		pssd.SizeInBytes = sizeof(pipeline_desc);
		res = device_2->CreatePipelineState(&pssd, IID_PPV_ARGS(pso.GetAddressOf()));
	} else {
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = pipeline_desc.ComputeDescV0();
		res = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), PipelineID(), "Create(Compute)PipelineState failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	PipelineInfo *pipeline_info = memnew(PipelineInfo);
	pipeline_info->pso = pso;
	pipeline_info->shader_info = shader_info_in;

	return PipelineID(pipeline_info);
}

/********************/
/**** RAYTRACING ****/
/********************/

// ---- ACCELERATION STRUCTURES ----

// GodotNext: d3d12_dxr (#118). RD's build flags, geometry flags and instance flags have D3D12's values,
// so they pass through. RD's ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FLIP_FACING_BIT is D3D12's
// TRIANGLE_FRONT_COUNTERCLOCKWISE, which reverses the default facing as Vulkan's FLIP_FACING does.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_LOW_MEMORY_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT, D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT, D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FLIP_FACING_BIT, D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT, D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_NO_OPAQUE_BIT, D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE));
static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) == RDD::D3D12_ACCELERATION_STRUCTURE_INSTANCE_SIZE);

// Vertex formats a triangle geometry accepts: the tier 1.0 list plus the formats tier 1.1 adds. Ray
// query needs tier 1.1, so every listed format is available whenever acceleration structures are.
static bool _d3d12_acceleration_structure_vertex_format_supported(DXGI_FORMAT p_format) {
	switch (p_format) {
		// Tier 1.0.
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		// Tier 1.1.
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R8G8_SNORM:
			return true;
		default:
			return false;
	}
}

bool RenderingDeviceDriverD3D12::acceleration_structure_vertex_format_is_supported(DataFormat p_format) {
	if (!ray_query_caps.ray_query || p_format >= DATA_FORMAT_MAX) {
		return false;
	}
	// The RD list keeps the component order; the DXGI list checks the table maps it onto a DXR format.
	return d3d12_acceleration_structure_vertex_format_supported(p_format) && _d3d12_acceleration_structure_vertex_format_supported(RD_TO_D3D12_FORMAT[p_format].general_format);
}

RDD::BufferID RenderingDeviceDriverD3D12::_acceleration_structure_buffer_create(uint64_t p_size, D3D12_GPU_VIRTUAL_ADDRESS &r_address) {
	// Acceleration structures start on 256-byte boundaries. Without tight alignment buffers are placed at
	// 64 KiB. With it, which D3D12MA uses whenever the device supports it, a buffer may start on any 8-byte
	// boundary, and Agility SDK 1.618 takes no alignment floor for a buffer. So the buffer gets 256 bytes
	// more and the structure starts at its first 256-byte boundary.
	const uint64_t alignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
	const uint64_t padding = misc_features_support.tight_alignment_supported ? alignment : 0;
	const BufferID buffer = buffer_create(STEPIFY(p_size, alignment) + padding, BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT, MEMORY_ALLOCATION_TYPE_GPU, 0);
	if (buffer) {
		r_address = STEPIFY(((const BufferInfo *)buffer.id)->gpu_virtual_address, alignment);
	}
	return buffer;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS RenderingDeviceDriverD3D12::_acceleration_structure_inputs(const AccelerationStructureInfo *p_info, uint32_t p_instance_count, D3D12_GPU_VIRTUAL_ADDRESS p_instances, bool p_update) const {
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = p_info->type;
	inputs.Flags = p_info->flags;
	if (p_update) {
		inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	}
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	if (p_info->type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
		inputs.NumDescs = p_instance_count;
		inputs.InstanceDescs = p_instances;
	} else {
		inputs.NumDescs = p_info->geometries.size();
		inputs.pGeometryDescs = p_info->geometries.ptr();
	}
	return inputs;
}

bool RenderingDeviceDriverD3D12::_acceleration_structure_allocate(AccelerationStructureInfo *p_info, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &p_inputs) {
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild_info = {};
	device_5->GetRaytracingAccelerationStructurePrebuildInfo(&p_inputs, &prebuild_info);
	ERR_FAIL_COND_V_MSG(prebuild_info.ResultDataMaxSizeInBytes == 0, false, "D3D12 reported no size for an acceleration structure.");

	p_info->buffer = _acceleration_structure_buffer_create(prebuild_info.ResultDataMaxSizeInBytes, p_info->gpu_virtual_address);
	ERR_FAIL_COND_V_MSG(!p_info->buffer, false, "Couldn't create the buffer of a D3D12 acceleration structure.");
	p_info->size_bytes = prebuild_info.ResultDataMaxSizeInBytes;
	p_info->scratch_size = prebuild_info.ScratchDataSizeInBytes;
	// 0 without ALLOW_UPDATE; RenderingDevice refuses an UPDATE of such a structure first.
	p_info->update_scratch_size = prebuild_info.UpdateScratchDataSizeInBytes;
	return true;
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	// GodotNext: d3d12_dxr (#118)
	ERR_FAIL_COND_V_MSG(!ray_query_caps.ray_query, AccelerationStructureID(), vformat("D3D12 has no ray query on this device (it needs %s).", ray_query_caps.missing));
	ERR_FAIL_COND_V(p_geometries.size() == 0 || p_geometries.size() > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE, AccelerationStructureID());

	AccelerationStructureInfo *as_info = memnew(AccelerationStructureInfo);
	as_info->type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	as_info->flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(uint32_t)p_flags;
	as_info->geometries.resize(p_geometries.size());

	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		const AccelerationStructureGeometry &geometry = p_geometries[i];
		BufferInfo *vertex_buffer = (BufferInfo *)geometry.vertex_buffer.id;

		D3D12_RAYTRACING_GEOMETRY_DESC &desc = as_info->geometries[i];
		desc = {};
		desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		desc.Flags = (D3D12_RAYTRACING_GEOMETRY_FLAGS)(uint32_t)geometry.flags;
		desc.Triangles.Transform3x4 = 0;
		desc.Triangles.VertexFormat = RD_TO_D3D12_FORMAT[geometry.vertex_format].general_format;
		desc.Triangles.VertexCount = geometry.vertex_count;
		// The real GPU virtual address: buffer_get_device_address() returns spirv2dxil's descriptor
		// encoding instead.
		desc.Triangles.VertexBuffer.StartAddress = vertex_buffer->gpu_virtual_address + geometry.vertex_offset;
		desc.Triangles.VertexBuffer.StrideInBytes = geometry.vertex_stride;
		if (!as_info->input_buffers.has(vertex_buffer)) {
			as_info->input_buffers.push_back(vertex_buffer);
		}

		if (geometry.index_buffer) {
			BufferInfo *index_buffer = (BufferInfo *)geometry.index_buffer.id;
			desc.Triangles.IndexFormat = geometry.index_format == INDEX_BUFFER_FORMAT_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
			desc.Triangles.IndexCount = geometry.index_count;
			desc.Triangles.IndexBuffer = index_buffer->gpu_virtual_address + geometry.index_offset;
			if (!as_info->input_buffers.has(index_buffer)) {
				as_info->input_buffers.push_back(index_buffer);
			}
		} else {
			desc.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
			desc.Triangles.IndexCount = 0;
			desc.Triangles.IndexBuffer = 0;
		}
	}

	if (!_acceleration_structure_allocate(as_info, _acceleration_structure_inputs(as_info, 0, 0, false))) {
		memdelete(as_info);
		return AccelerationStructureID();
	}
	return AccelerationStructureID(as_info);
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
	// GodotNext: d3d12_dxr (#118)
	ERR_FAIL_COND_V_MSG(!ray_query_caps.ray_query, AccelerationStructureID(), vformat("D3D12 has no ray query on this device (it needs %s).", ray_query_caps.missing));
	ERR_FAIL_COND_V_MSG(p_max_instance_count > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE, AccelerationStructureID(), vformat("A D3D12 TLAS holds at most %d instances.", D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE));

	AccelerationStructureInfo *as_info = memnew(AccelerationStructureInfo);
	as_info->type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	as_info->flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(uint32_t)p_flags;
	// Sized for the maximum: a build with fewer instances fits.
	if (!_acceleration_structure_allocate(as_info, _acceleration_structure_inputs(as_info, MAX(p_max_instance_count, 1u), 0, false))) {
		memdelete(as_info);
		return AccelerationStructureID();
	}
	return AccelerationStructureID(as_info);
}

void RenderingDeviceDriverD3D12::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
	// GodotNext: d3d12_dxr (#118). D3D12_RAYTRACING_INSTANCE_DESC: a row-major 3x4 object-to-world
	// matrix, 24-bit ID and hit group offset, 8-bit mask and flags, and the BLAS GPU address. It has bit
	// fields, so it is filled on the stack and copied at once (the target may be write-combined).
	D3D12_RAYTRACING_INSTANCE_DESC desc = {};
	for (int row = 0; row < 3; row++) {
		desc.Transform[row][0] = p_instance.transform.basis.rows[row][0];
		desc.Transform[row][1] = p_instance.transform.basis.rows[row][1];
		desc.Transform[row][2] = p_instance.transform.basis.rows[row][2];
		desc.Transform[row][3] = p_instance.transform.origin[row];
	}
	desc.InstanceID = p_instance.id & 0xFFFFFF;
	desc.InstanceMask = p_instance.mask;
	desc.InstanceContributionToHitGroupIndex = p_instance.hit_sbt_offset & 0xFFFFFF;
	desc.Flags = (uint32_t)p_instance.flags & 0xFF;
	const AccelerationStructureInfo *blas_info = (const AccelerationStructureInfo *)p_instance.blas.id;
	desc.AccelerationStructure = blas_info != nullptr ? blas_info->gpu_virtual_address : 0;
	memcpy(r_driver_instance, &desc, sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
}

uint64_t RenderingDeviceDriverD3D12::acceleration_structure_get_instance_reference(AccelerationStructureID p_acceleration_structure) {
	// GodotNext: d3d12_dxr (#118). A GPU-written D3D12_RAYTRACING_INSTANCE_DESC names the BLAS by its
	// GPU virtual address, like the Vulkan device address.
	const AccelerationStructureInfo *as_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	return as_info != nullptr ? as_info->gpu_virtual_address : 0;
}

void RenderingDeviceDriverD3D12::acceleration_structure_free(AccelerationStructureID p_acceleration_structure) {
	// GodotNext: d3d12_dxr (#118)
	AccelerationStructureInfo *as_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL(as_info);
	if (as_info->buffer) {
		buffer_free(as_info->buffer);
	}
	memdelete(as_info);
}

uint32_t RenderingDeviceDriverD3D12::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure, AccelerationStructureBuildMode p_mode) {
	// GodotNext: as_build_modes, d3d12_dxr (#118). RenderingDevice places each build's scratch at a
	// 256-byte boundary of its ring (LIMIT_MIN_ACCELERATION_STRUCTURE_SCRATCH_OFFSET_ALIGNMENT), counted
	// from the ring's start. Under tight alignment the ring itself may start on any 8-byte boundary, so each
	// build asks for 256 bytes more and starts at the first 256-byte boundary of its region
	// (_acceleration_structure_scratch_address).
	const AccelerationStructureInfo *as_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL_V(as_info, 0);
	const uint64_t size = p_mode == ACCELERATION_STRUCTURE_BUILD_MODE_UPDATE ? as_info->update_scratch_size : as_info->scratch_size;
	const uint64_t padding = misc_features_support.tight_alignment_supported ? (uint64_t)D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT : 0;
	const uint64_t aligned = MAX(STEPIFY(size, (uint64_t)D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT), (uint64_t)D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT) + padding;
	ERR_FAIL_COND_V_MSG(aligned > UINT32_MAX, 0, "Acceleration-structure build scratch exceeds 4 GiB.");
	return (uint32_t)aligned;
}

uint64_t RenderingDeviceDriverD3D12::acceleration_structure_get_size_bytes(AccelerationStructureID p_acceleration_structure) {
	// GodotNext: d3d12_dxr (#118). ResultDataMaxSizeInBytes, or the compacted size.
	const AccelerationStructureInfo *as_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	return as_info != nullptr ? as_info->size_bytes : 0;
}

bool RenderingDeviceDriverD3D12::acceleration_structure_compaction_supported() const {
	// GodotNext: d3d12_dxr (#118). Compaction is core DXR (tier 1.0).
	return ray_query_caps.ray_query;
}

RDD::QueryPoolID RenderingDeviceDriverD3D12::acceleration_structure_size_query_pool_create(uint32_t p_count) {
	// GodotNext: d3d12_dxr (#118)
	ERR_FAIL_COND_V(p_count == 0, QueryPoolID());
	const uint64_t size = (uint64_t)p_count * sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC);
	AccelerationStructureSizeQueryPoolInfo *pool = memnew(AccelerationStructureSizeQueryPoolInfo);
	pool->count = p_count;
	pool->gpu_buffer = buffer_create(size, BUFFER_USAGE_STORAGE_BIT | BUFFER_USAGE_TRANSFER_FROM_BIT, MEMORY_ALLOCATION_TYPE_GPU, 0);
	pool->readback_buffer = buffer_create(size, BUFFER_USAGE_TRANSFER_TO_BIT, MEMORY_ALLOCATION_TYPE_CPU, 0);
	if (!pool->gpu_buffer || !pool->readback_buffer) {
		acceleration_structure_size_query_pool_free(QueryPoolID(pool));
		ERR_FAIL_V_MSG(QueryPoolID(), "Couldn't create the buffers of a D3D12 compacted-size query pool.");
	}
	return QueryPoolID(pool);
}

void RenderingDeviceDriverD3D12::acceleration_structure_size_query_pool_free(QueryPoolID p_pool_id) {
	// GodotNext: d3d12_dxr (#118)
	AccelerationStructureSizeQueryPoolInfo *pool = (AccelerationStructureSizeQueryPoolInfo *)p_pool_id.id;
	ERR_FAIL_NULL(pool);
	if (pool->gpu_buffer) {
		buffer_free(pool->gpu_buffer);
	}
	if (pool->readback_buffer) {
		buffer_free(pool->readback_buffer);
	}
	memdelete(pool);
}

void RenderingDeviceDriverD3D12::acceleration_structure_size_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	// GodotNext: d3d12_dxr (#118). RenderingDevice reads the pool once its frame has completed.
	const AccelerationStructureSizeQueryPoolInfo *pool = (const AccelerationStructureSizeQueryPoolInfo *)p_pool_id.id;
	ERR_FAIL_NULL(pool);
	ERR_FAIL_COND(p_query_count > pool->count);
	const uint8_t *data = buffer_map(pool->readback_buffer);
	if (data == nullptr) {
		memset(r_results, 0, sizeof(uint64_t) * p_query_count);
		ERR_FAIL_MSG("Couldn't map the readback buffer of a D3D12 compacted-size query pool.");
	}
	memcpy(r_results, data, sizeof(uint64_t) * p_query_count);
	buffer_unmap(pool->readback_buffer);
}

void RenderingDeviceDriverD3D12::command_acceleration_structure_write_compacted_size(CommandBufferID p_cmd_buffer, VectorView<AccelerationStructureID> p_acceleration_structures, QueryPoolID p_pool_id, uint32_t p_first) {
	// GodotNext: d3d12_dxr (#118). The postbuild info goes to the pool's UAV buffer (8-byte aligned
	// entries, one per structure, in order), then the written range is copied to its readback buffer.
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	AccelerationStructureSizeQueryPoolInfo *pool = (AccelerationStructureSizeQueryPoolInfo *)p_pool_id.id;
	ERR_FAIL_NULL(pool);
	const uint32_t count = p_acceleration_structures.size();
	ERR_FAIL_COND(count == 0 || p_first + count > pool->count);
	BufferInfo *gpu_buffer = (BufferInfo *)pool->gpu_buffer.id;
	const BufferInfo *readback_buffer = (const BufferInfo *)pool->readback_buffer.id;
	const uint64_t entry_size = sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC);
	const uint64_t offset = p_first * entry_size;

	thread_local LocalVector<D3D12_GPU_VIRTUAL_ADDRESS> sources;
	sources.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		sources[i] = ((const AccelerationStructureInfo *)p_acceleration_structures[i].id)->gpu_virtual_address;
	}

	if (barrier_capabilities.enhanced_barriers_supported) {
		D3D12_BUFFER_BARRIER barrier = {};
		barrier.SyncBefore = D3D12_BARRIER_SYNC_COPY;
		barrier.AccessBefore = D3D12_BARRIER_ACCESS_COPY_SOURCE;
		barrier.SyncAfter = D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
		barrier.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		barrier.pResource = gpu_buffer->resource;
		barrier.Size = UINT64_MAX;
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_BUFFER;
		group.NumBarriers = 1;
		group.pBufferBarriers = &barrier;
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	} else {
		_resource_transition_batch(cmd_buf_info, gpu_buffer, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buf_info);
	}

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postbuild_desc = {};
	postbuild_desc.DestBuffer = gpu_buffer->gpu_virtual_address + offset;
	postbuild_desc.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
	cmd_buf_info->cmd_list_4->EmitRaytracingAccelerationStructurePostbuildInfo(&postbuild_desc, count, sources.ptr());

	if (barrier_capabilities.enhanced_barriers_supported) {
		D3D12_BUFFER_BARRIER barrier = {};
		barrier.SyncBefore = D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
		barrier.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		barrier.SyncAfter = D3D12_BARRIER_SYNC_COPY;
		barrier.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
		barrier.pResource = gpu_buffer->resource;
		barrier.Size = UINT64_MAX;
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_BUFFER;
		group.NumBarriers = 1;
		group.pBufferBarriers = &barrier;
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	} else {
		_resource_transition_batch(cmd_buf_info, gpu_buffer, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
		_resource_transitions_flush(cmd_buf_info);
	}
	cmd_buf_info->cmd_list->CopyBufferRegion(readback_buffer->resource, offset, gpu_buffer->resource, offset, count * entry_size);
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::acceleration_structure_create_compacted(AccelerationStructureID p_src, uint64_t p_size) {
	// GodotNext: d3d12_dxr (#118)
	const AccelerationStructureInfo *src = (const AccelerationStructureInfo *)p_src.id;
	ERR_FAIL_NULL_V(src, AccelerationStructureID());
	ERR_FAIL_COND_V(p_size == 0, AccelerationStructureID());

	AccelerationStructureInfo *as_info = memnew(AccelerationStructureInfo);
	// Later builds of the compacted copy would use the source's inputs.
	as_info->type = src->type;
	as_info->flags = src->flags;
	as_info->scratch_size = src->scratch_size;
	as_info->update_scratch_size = src->update_scratch_size;
	as_info->geometries = src->geometries;
	as_info->input_buffers = src->input_buffers;
	as_info->buffer = _acceleration_structure_buffer_create(p_size, as_info->gpu_virtual_address);
	if (!as_info->buffer) {
		memdelete(as_info);
		ERR_FAIL_V_MSG(AccelerationStructureID(), "Couldn't create the buffer of a compacted D3D12 acceleration structure.");
	}
	as_info->size_bytes = p_size;
	return AccelerationStructureID(as_info);
}

void RenderingDeviceDriverD3D12::command_copy_acceleration_structure_compact(CommandBufferID p_cmd_buffer, AccelerationStructureID p_src, AccelerationStructureID p_dst) {
	// GodotNext: d3d12_dxr (#118)
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const AccelerationStructureInfo *src = (const AccelerationStructureInfo *)p_src.id;
	const AccelerationStructureInfo *dst = (const AccelerationStructureInfo *)p_dst.id;
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}
	cmd_buf_info->cmd_list_4->CopyRaytracingAccelerationStructure(dst->gpu_virtual_address, src->gpu_virtual_address, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
	_acceleration_structure_uav_barrier(cmd_buf_info, dst);
}

void RenderingDeviceDriverD3D12::_acceleration_structure_uav_barrier(CommandBufferInfo *p_cmd_buf_info, const AccelerationStructureInfo *p_info) {
	// GodotNext: d3d12_dxr (#118). Legacy barriers only. RenderingDevice's graph emits no barriers for a
	// driver that does not honor them, so the driver orders acceleration-structure writes itself: a UAV
	// barrier on the structure's buffer after every build or copy that writes it, so later builds,
	// copies, postbuild queries and ray queries read finished data, and one before a build, so it does
	// not overwrite a structure that earlier work still reads. Enhanced barriers come from the graph.
	if (barrier_capabilities.enhanced_barriers_supported) {
		return;
	}
	const BufferInfo *buf_info = (const BufferInfo *)p_info->buffer.id;
	const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::UAV(buf_info->resource);
	p_cmd_buf_info->cmd_list->ResourceBarrier(1, &barrier);
}

// ----- PIPELINE -----

// GodotNext: d3d12_rt_pipelines (#121). RT pipelines are DXR state objects made of the stages' DXIL libraries (plan
// §21.1 GD-4). Each stage of each pipeline shader becomes one DXIL library subobject that exports its "main" under a
// name of its own, so one shader can be part of many pipelines and collections. The global root signature is the
// layout-defining shader's, which binds every binding the pipeline's shaders declare (RenderingShaderContainerD3D12).
// A hit group's shader record arrives through a local root signature: root constants that its shaders read as the
// constant buffer RenderingShaderContainerD3D12::SHADER_RECORD_REGISTER. The state object is built after the approach of
// upstream Godot pull request #118654 (DXIL library subobjects with renamed exports, a hit group subobject per hit
// group, and one shader config and pipeline config), extended with records, libraries and the payload rules.

ID3D12RootSignature *RenderingDeviceDriverD3D12::_get_local_root_signature(uint32_t p_record_size) {
	ERR_FAIL_COND_V(p_record_size == 0 || p_record_size > LOCAL_ROOT_SIGNATURE_MAX_SIZE || (p_record_size % 16) != 0, nullptr);
	MutexLock lock(local_root_signatures_mutex);
	Microsoft::WRL::ComPtr<ID3D12RootSignature> &root_signature = local_root_signatures[p_record_size / 16 - 1];
	if (root_signature) {
		return root_signature.Get();
	}

	CD3DX12_ROOT_PARAMETER1 record;
	record.InitAsConstants(p_record_size / sizeof(uint32_t), RenderingShaderContainerD3D12::SHADER_RECORD_REGISTER, RenderingShaderContainerD3D12::ROOT_CONSTANT_SPACE);
	CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Init_1_1(1, &record, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE);
	ComPtr<ID3DBlob> blob;
	ComPtr<ID3DBlob> error_blob;
	HRESULT res = D3DX12SerializeVersionedRootSignature(context_driver->lib_d3d12, &desc, D3D_ROOT_SIGNATURE_VERSION_1_1, blob.GetAddressOf(), error_blob.GetAddressOf());
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), nullptr, vformat("Serializing the local root signature of a %d-byte shader record failed with error 0x%08ux.", p_record_size, (uint64_t)res));
	res = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_signature.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), nullptr, vformat("CreateRootSignature failed for the local root signature of a %d-byte shader record, with error 0x%08ux.", p_record_size, (uint64_t)res));
	return root_signature.Get();
}

String RenderingDeviceDriverD3D12::raytracing_pipeline_get_create_error(VectorView<PipelineShader> p_shaders, VectorView<HitGroup> p_hit_groups) {
	auto stage_data = [&](uint32_t p_index) -> const RenderingShaderContainerD3D12::RaytracingStageDataD3D12 & {
		const ShaderInfo *shader_info = (const ShaderInfo *)p_shaders[p_index].shader.id;
		return shader_info->raytracing_stages[p_shaders[p_index].shader_stage - SHADER_STAGE_RAYGEN];
	};

	static_assert(LOCAL_ROOT_SIGNATURE_MAX_SIZE == RDRTPipeline::MAX_HIT_GROUP_RECORD_SIZE);
	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		const ShaderInfo *shader_info = (const ShaderInfo *)p_shaders[i].shader.id;
		const String error = RDRTPipeline::get_d3d12_stage_error(i, p_shaders[i].shader_stage, shader_info->has_raytracing_stage_data, shader_info->has_raytracing_stage_data ? stage_data(i).record_size : 0);
		if (!error.is_empty()) {
			return error;
		}
	}

	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		const HitGroup &hit_group = p_hit_groups[i];
		RDRTPipeline::StageInterface interfaces[3];
		const RDRTPipeline::StageInterface *stages[3] = {};
		const uint32_t indices[3] = { hit_group.any_hit_shader_index, hit_group.closest_hit_shader_index, hit_group.intersection_shader_index };
		for (uint32_t j = 0; j < 3; j++) {
			if (indices[j] == UINT32_MAX) {
				continue;
			}
			const RenderingShaderContainerD3D12::RaytracingStageDataD3D12 &data = stage_data(indices[j]);
			interfaces[j].payload_size = data.incoming_payload_size;
			interfaces[j].payload_declared = (data.flags & RenderingShaderContainerD3D12::RAYTRACING_STAGE_PAYLOAD_DECLARED) != 0;
			interfaces[j].attribute_size = data.attribute_size;
			interfaces[j].attributes_declared = (data.flags & RenderingShaderContainerD3D12::RAYTRACING_STAGE_ATTRIBUTES_DECLARED) != 0;
			stages[j] = &interfaces[j];
		}
		const String error = RDRTPipeline::get_hit_group_interface_error(i, stages[0], stages[1], stages[2]);
		if (!error.is_empty()) {
			return error;
		}
	}
	return String();
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::_raytracing_state_object_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader, bool p_library, uint32_t p_max_payload_size) {
	ERR_FAIL_COND_V_MSG(!raytracing_pipeline_caps.pipeline, RaytracingPipelineID(), "This D3D12 device has no RT pipelines (SUPPORTS_RAYTRACING_PIPELINE).");
	ERR_FAIL_COND_V(p_library && !raytracing_pipeline_caps.library, RaytracingPipelineID());
	const ShaderInfo *layout_shader_info = (const ShaderInfo *)p_layout_defining_shader.id;
	ERR_FAIL_NULL_V(layout_shader_info, RaytracingPipelineID());

	const uint64_t number = raytracing_state_object_count.increment();
	CD3DX12_STATE_OBJECT_DESC desc(p_library ? D3D12_STATE_OBJECT_TYPE_COLLECTION : D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);

	// The DXIL library of each stage, with its specialization constants. The subobjects point at the bytecode, so it
	// lives until the state object is created.
	LocalVector<Vector<uint8_t>> bytecodes;
	LocalVector<Char16String> shader_names;
	uint32_t payload_size = 0;
	uint32_t attribute_size = RDRTPipeline::TRIANGLE_ATTRIBUTE_SIZE;
	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		const ShaderInfo *shader_info = (const ShaderInfo *)p_shaders[i].shader.id;
		const ShaderStage stage = p_shaders[i].shader_stage;
		ERR_FAIL_COND_V(stage < SHADER_STAGE_RAYGEN || stage > SHADER_STAGE_INTERSECTION, RaytracingPipelineID());
		HashMap<ShaderStage, Vector<uint8_t>> stages_bytecode;
		ERR_FAIL_COND_V(!_shader_apply_specialization_constants(shader_info, p_shaders[i].specialization_constants, stages_bytecode), RaytracingPipelineID());
		const Vector<uint8_t> *bytecode = stages_bytecode.getptr(stage);
		ERR_FAIL_NULL_V_MSG(bytecode, RaytracingPipelineID(), vformat("The shader has no %s stage.", RDRTPipeline::get_stage_name(stage)));
		bytecodes.push_back(*bytecode);
		shader_names.push_back(vformat("gn%d_s%d", number, i).utf16());

		const RenderingShaderContainerD3D12::RaytracingStageDataD3D12 &stage_data = shader_info->raytracing_stages[stage - SHADER_STAGE_RAYGEN];
		payload_size = MAX(payload_size, stage_data.payload_size);
		attribute_size = MAX(attribute_size, stage_data.attribute_size);
	}
	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		CD3DX12_DXIL_LIBRARY_SUBOBJECT *library = desc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
		const D3D12_SHADER_BYTECODE bytecode = { bytecodes[i].ptr(), (SIZE_T)bytecodes[i].size() };
		library->SetDXILLibrary(&bytecode);
		library->DefineExport((LPCWSTR)shader_names[i].get_data(), L"main");
	}

	// The shader groups, in group order.
	RaytracingPipelineInfo *info = memnew(RaytracingPipelineInfo);
	info->collection = p_library;
	info->root_signature = layout_shader_info->root_signature;
	info->root_signature_crc = layout_shader_info->root_signature_crc;
	for (uint32_t i = 0; i < p_raygen_shader_indices.size(); i++) {
		info->group_names.push_back(shader_names[p_raygen_shader_indices[i]]);
	}
	for (uint32_t i = 0; i < p_miss_shader_indices.size(); i++) {
		info->group_names.push_back(shader_names[p_miss_shader_indices[i]]);
	}
	uint32_t record_size = 0;
	LocalVector<Char16String> hit_group_names;
	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		const HitGroup &hit_group = p_hit_groups[i];
		hit_group_names.push_back(vformat("gn%d_g%d", number, i).utf16());
		CD3DX12_HIT_GROUP_SUBOBJECT *group = desc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
		group->SetHitGroupExport((LPCWSTR)hit_group_names[i].get_data());
		group->SetHitGroupType(hit_group.intersection_shader_index != UINT32_MAX ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES);
		const uint32_t indices[3] = { hit_group.any_hit_shader_index, hit_group.closest_hit_shader_index, hit_group.intersection_shader_index };
		for (uint32_t j = 0; j < 3; j++) {
			if (indices[j] == UINT32_MAX) {
				continue;
			}
			const LPCWSTR name = (LPCWSTR)shader_names[indices[j]].get_data();
			if (j == 0) {
				group->SetAnyHitShaderImport(name);
			} else if (j == 1) {
				group->SetClosestHitShaderImport(name);
			} else {
				group->SetIntersectionShaderImport(name);
			}
			const ShaderInfo *shader_info = (const ShaderInfo *)p_shaders[indices[j]].shader.id;
			record_size = MAX(record_size, shader_info->raytracing_stages[p_shaders[indices[j]].shader_stage - SHADER_STAGE_RAYGEN].record_size);
		}
		info->group_names.push_back(hit_group_names[i]);
	}

	// Libraries, and the pipelines linked from them, declare the payload size RenderingDevice gives and the largest
	// hit attributes, so all of them match; a pipeline declares what its stages use.
	CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT *shader_config = desc.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>();
	if (p_library) {
		shader_config->Config(p_max_payload_size, D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES);
	} else {
		shader_config->Config(MAX(payload_size, (uint32_t)sizeof(uint32_t)), MIN(attribute_size, (uint32_t)D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES));
	}
	CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT *pipeline_config = desc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT>();
	pipeline_config->Config(p_max_trace_recursion_depth);
	CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT *global_root_signature = desc.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>();
	global_root_signature->SetRootSignature(layout_shader_info->root_signature.Get());

	// Every hit group gets the local root signature of the largest record its pipeline's hit shaders read, so a shader
	// that is part of several hit groups has one local root signature. RenderingDevice makes every hit group's record at
	// least that big (raytracing_pipeline_get_hit_group_record_size()).
	info->hit_group_record_size = record_size;
	if (record_size > 0) {
		ID3D12RootSignature *local_root_signature = _get_local_root_signature(record_size);
		if (local_root_signature == nullptr) {
			memdelete(info);
			ERR_FAIL_V(RaytracingPipelineID());
		}
		CD3DX12_LOCAL_ROOT_SIGNATURE_SUBOBJECT *local = desc.CreateSubobject<CD3DX12_LOCAL_ROOT_SIGNATURE_SUBOBJECT>();
		local->SetRootSignature(local_root_signature);
		CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT *association = desc.CreateSubobject<CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT>();
		association->SetSubobjectToAssociate(*local);
		for (const Char16String &name : hit_group_names) {
			association->AddExport((LPCWSTR)name.get_data());
		}
	}

	// A collection that a pipeline with additions can import, and that AddToStateObject() can add.
	if (p_library) {
		CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT *config = desc.CreateSubobject<CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT>();
		config->SetFlags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);
	}

	ComPtr<ID3D12StateObject> state_object;
	const HRESULT res = device_5->CreateStateObject(desc, IID_PPV_ARGS(state_object.GetAddressOf()));
	if (!SUCCEEDED(res)) {
		memdelete(info);
		ERR_FAIL_V_MSG(RaytracingPipelineID(), vformat("CreateStateObject failed for a D3D12 raytracing %s with error 0x%08ux.", p_library ? "pipeline library (collection)" : "pipeline", (uint64_t)res));
	}
	info->state_object = state_object;
	if (!p_library && !_raytracing_get_identifiers(info, state_object.Get(), 0)) {
		memdelete(info);
		ERR_FAIL_V(RaytracingPipelineID());
	}
	return RaytracingPipelineID(info);
}

bool RenderingDeviceDriverD3D12::_raytracing_get_identifiers(RaytracingPipelineInfo *p_info, ID3D12StateObject *p_state_object, uint32_t p_first_group) {
	ComPtr<ID3D12StateObjectProperties> properties;
	HRESULT res = p_state_object->QueryInterface(IID_PPV_ARGS(properties.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, vformat("A D3D12 raytracing state object has no ID3D12StateObjectProperties (error 0x%08ux).", (uint64_t)res));
	p_info->identifiers.resize(p_info->group_names.size() * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	for (uint32_t i = p_first_group; i < p_info->group_names.size(); i++) {
		const void *identifier = properties->GetShaderIdentifier((LPCWSTR)p_info->group_names[i].get_data());
		ERR_FAIL_NULL_V_MSG(identifier, false, "A D3D12 raytracing state object has no shader identifier for " + String::utf16(p_info->group_names[i].get_data()) + ".");
		memcpy(p_info->identifiers.ptr() + uint64_t(i) * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	}
	return true;
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) {
	return _raytracing_state_object_create(p_shaders, p_raygen_shader_indices, p_miss_shader_indices, p_hit_groups, p_max_trace_recursion_depth, p_layout_defining_shader, false, 0);
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_library_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, uint32_t p_max_payload_size, ShaderID p_layout_defining_shader) {
	return _raytracing_state_object_create(p_shaders, p_raygen_shader_indices, p_miss_shader_indices, p_hit_groups, p_max_trace_recursion_depth, p_layout_defining_shader, true, p_max_payload_size);
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_link(VectorView<RaytracingPipelineID> p_libraries, uint32_t p_max_trace_recursion_depth, uint32_t p_max_payload_size, ShaderID p_layout_defining_shader) {
	ERR_FAIL_COND_V(!raytracing_pipeline_caps.library, RaytracingPipelineID());
	ERR_FAIL_COND_V(p_libraries.size() == 0, RaytracingPipelineID());
	const ShaderInfo *layout_shader_info = (const ShaderInfo *)p_layout_defining_shader.id;
	ERR_FAIL_NULL_V(layout_shader_info, RaytracingPipelineID());

	// The collections hold every subobject their exports need (configs and root signatures), so the pipeline is the
	// collections plus the flag that lets AddToStateObject() grow it.
	CD3DX12_STATE_OBJECT_DESC desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
	RaytracingPipelineInfo *info = memnew(RaytracingPipelineInfo);
	info->root_signature = layout_shader_info->root_signature;
	info->root_signature_crc = layout_shader_info->root_signature_crc;
	info->library_count = p_libraries.size();
	for (uint32_t i = 0; i < p_libraries.size(); i++) {
		const RaytracingPipelineInfo *library = (const RaytracingPipelineInfo *)p_libraries[i].id;
		if (library == nullptr || !library->collection) {
			memdelete(info);
			ERR_FAIL_V_MSG(RaytracingPipelineID(), vformat("Library %d of a D3D12 link is not a pipeline library.", i));
		}
		CD3DX12_EXISTING_COLLECTION_SUBOBJECT *collection = desc.CreateSubobject<CD3DX12_EXISTING_COLLECTION_SUBOBJECT>();
		collection->SetExistingCollection(library->state_object.Get());
		for (const Char16String &name : library->group_names) {
			info->group_names.push_back(name);
		}
		info->hit_group_record_size = MAX(info->hit_group_record_size, library->hit_group_record_size);
	}
	CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT *config = desc.CreateSubobject<CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT>();
	config->SetFlags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);

	ComPtr<ID3D12StateObject> state_object;
	const HRESULT res = device_5->CreateStateObject(desc, IID_PPV_ARGS(state_object.GetAddressOf()));
	if (!SUCCEEDED(res)) {
		memdelete(info);
		ERR_FAIL_V_MSG(RaytracingPipelineID(), vformat("CreateStateObject failed to link %d D3D12 raytracing pipeline libraries, with error 0x%08ux.", p_libraries.size(), (uint64_t)res));
	}
	info->state_object = state_object;
	if (!_raytracing_get_identifiers(info, state_object.Get(), 0)) {
		memdelete(info);
		ERR_FAIL_V(RaytracingPipelineID());
	}
	return RaytracingPipelineID(info);
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_link_add(RaytracingPipelineID p_base, uint32_t p_base_library_count, VectorView<RaytracingPipelineID> p_libraries, uint32_t p_max_trace_recursion_depth, uint32_t p_max_payload_size, ShaderID p_layout_defining_shader) {
	ERR_FAIL_COND_V(!raytracing_pipeline_caps.library || !device_7, RaytracingPipelineID());
	const RaytracingPipelineInfo *base = (const RaytracingPipelineInfo *)p_base.id;
	ERR_FAIL_NULL_V(base, RaytracingPipelineID());
	ERR_FAIL_COND_V_MSG(base->collection || base->library_count != p_base_library_count || p_base_library_count > p_libraries.size(), RaytracingPipelineID(), "The base of a D3D12 link that adds libraries must be the pipeline linked from the first of them.");
	if (p_base_library_count == p_libraries.size()) {
		return raytracing_pipeline_link(p_libraries, p_max_trace_recursion_depth, p_max_payload_size, p_layout_defining_shader);
	}

	// AddToStateObject() compiles nothing that the base holds: the addition is only the new collections. The new state
	// object keeps the base's shader identifiers, so only the new groups' are fetched.
	CD3DX12_STATE_OBJECT_DESC addition(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
	RaytracingPipelineInfo *info = memnew(RaytracingPipelineInfo);
	info->root_signature = base->root_signature;
	info->root_signature_crc = base->root_signature_crc;
	info->library_count = p_libraries.size();
	info->group_names = base->group_names;
	info->hit_group_record_size = base->hit_group_record_size;
	for (uint32_t i = p_base_library_count; i < p_libraries.size(); i++) {
		const RaytracingPipelineInfo *library = (const RaytracingPipelineInfo *)p_libraries[i].id;
		if (library == nullptr || !library->collection) {
			memdelete(info);
			ERR_FAIL_V_MSG(RaytracingPipelineID(), vformat("Library %d of a D3D12 link is not a pipeline library.", i));
		}
		CD3DX12_EXISTING_COLLECTION_SUBOBJECT *collection = addition.CreateSubobject<CD3DX12_EXISTING_COLLECTION_SUBOBJECT>();
		collection->SetExistingCollection(library->state_object.Get());
		for (const Char16String &name : library->group_names) {
			info->group_names.push_back(name);
		}
		info->hit_group_record_size = MAX(info->hit_group_record_size, library->hit_group_record_size);
	}
	CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT *config = addition.CreateSubobject<CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT>();
	config->SetFlags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);

	ComPtr<ID3D12StateObject> state_object;
	const HRESULT res = device_7->AddToStateObject(addition, base->state_object.Get(), IID_PPV_ARGS(state_object.GetAddressOf()));
	if (!SUCCEEDED(res)) {
		memdelete(info);
		ERR_FAIL_V_MSG(RaytracingPipelineID(), vformat("AddToStateObject failed to add %d D3D12 raytracing pipeline libraries, with error 0x%08ux.", p_libraries.size() - p_base_library_count, (uint64_t)res));
	}
	info->state_object = state_object;
	const uint32_t base_group_count = base->group_names.size();
	if (!_raytracing_get_identifiers(info, state_object.Get(), base_group_count)) {
		memdelete(info);
		ERR_FAIL_V(RaytracingPipelineID());
	}
	memcpy(info->identifiers.ptr(), base->identifiers.ptr(), uint64_t(base_group_count) * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	return RaytracingPipelineID(info);
}

void RenderingDeviceDriverD3D12::raytracing_pipeline_free(RDD::RaytracingPipelineID p_pipeline) {
	// GodotNext: d3d12_rt_pipelines (#121)
	RaytracingPipelineInfo *info = (RaytracingPipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL(info);
	memdelete(info);
}

// GodotNext: d3d12_rt_pipelines (#121). DispatchRays reads a hit group's local root arguments right after its
// identifier, so the hit shader binding table's stride must hold them, also where no hit group has record_data.
uint32_t RenderingDeviceDriverD3D12::raytracing_pipeline_get_hit_group_record_size(RaytracingPipelineID p_pipeline) {
	const RaytracingPipelineInfo *info = (const RaytracingPipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL_V(info, 0);
	return info->hit_group_record_size;
}

bool RenderingDeviceDriverD3D12::raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) {
	// GodotNext: d3d12_rt_pipelines (#121)
	const RaytracingPipelineInfo *info = (const RaytracingPipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL_V(info, false);
	ERR_FAIL_COND_V_MSG(info->collection, false, "A D3D12 raytracing pipeline library has no shader identifiers; link it first.");
	const uint32_t group_count = info->identifiers.size() / D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	for (uint32_t i = 0; i < p_group_indices.size(); i++) {
		const uint32_t group = p_group_index_offset + p_group_indices[i];
		ERR_FAIL_COND_V_MSG(group >= group_count, false, vformat("Shader group %d is past the %d groups of the D3D12 raytracing pipeline.", group, group_count));
		memcpy(r_data + uint64_t(i) * p_data_stride_bytes, info->identifiers.ptr() + uint64_t(group) * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	}
	return true;
}

// ----- COMMANDS -----

D3D12_GPU_VIRTUAL_ADDRESS RenderingDeviceDriverD3D12::_acceleration_structure_scratch_address(const BufferInfo *p_scratch_buffer, uint64_t p_scratch_offset) const {
	// GodotNext: d3d12_dxr (#118). The first 256-byte boundary of the build's scratch region. The region is
	// 256 bytes longer under tight alignment (acceleration_structure_get_scratch_size_bytes()); otherwise the
	// ring starts at 64 KiB and the offset is already aligned.
	return STEPIFY(p_scratch_buffer->gpu_virtual_address + p_scratch_offset, (uint64_t)D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
}

void RenderingDeviceDriverD3D12::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, uint64_t p_scratch_offset, AccelerationStructureBuildMode p_mode) {
	// GodotNext: as_build_modes, d3d12_dxr (#118). UPDATE refits in place: the structure is both the
	// source and the destination (PERFORM_UPDATE).
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	AccelerationStructureInfo *as_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL(as_info);
	BufferInfo *scratch_buffer = (BufferInfo *)p_scratch_buffer.id;
	const bool update = p_mode == ACCELERATION_STRUCTURE_BUILD_MODE_UPDATE;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		// Inputs are read in NON_PIXEL_SHADER_RESOURCE and scratch is written in UNORDERED_ACCESS.
		for (BufferInfo *input_buffer : as_info->input_buffers) {
			_resource_transition_batch(cmd_buf_info, input_buffer, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		_resource_transition_batch(cmd_buf_info, scratch_buffer, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buf_info);
		_acceleration_structure_uav_barrier(cmd_buf_info, as_info);
	}

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
	desc.Inputs = _acceleration_structure_inputs(as_info, 0, 0, update);
	desc.DestAccelerationStructureData = as_info->gpu_virtual_address;
	desc.SourceAccelerationStructureData = update ? as_info->gpu_virtual_address : 0;
	desc.ScratchAccelerationStructureData = _acceleration_structure_scratch_address(scratch_buffer, p_scratch_offset);
	cmd_buf_info->cmd_list_4->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);

	_acceleration_structure_uav_barrier(cmd_buf_info, as_info);
}

void RenderingDeviceDriverD3D12::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, uint64_t p_scratch_offset, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count, AccelerationStructureBuildMode p_mode) {
	// GodotNext: as_build_modes, d3d12_dxr (#118). The instances come from RenderingDevice's CPU-written
	// upload buffer or, through tlas_build_from_buffer, from a storage buffer the GPU wrote; each record
	// names its BLAS by GPU virtual address.
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	AccelerationStructureInfo *as_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL(as_info);
	BufferInfo *scratch_buffer = (BufferInfo *)p_scratch_buffer.id;
	BufferInfo *instance_buffer = (BufferInfo *)p_instance_buffer.id;
	const bool update = p_mode == ACCELERATION_STRUCTURE_BUILD_MODE_UPDATE;
	// Instance descriptions cannot be moved here. RenderingDevice keeps their offset 16-byte aligned, and tight
	// alignment places a buffer on at least an 8-byte boundary, so an unaligned instance buffer is refused.
	ERR_FAIL_COND_MSG((instance_buffer->gpu_virtual_address + p_instance_offset) % D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT != 0, "D3D12 top-level instance descriptions do not start on a 16-byte boundary.");

	if (!barrier_capabilities.enhanced_barriers_supported) {
		// An upload-heap instance buffer stays in GENERIC_READ, which already includes this state.
		_resource_transition_batch(cmd_buf_info, instance_buffer, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_resource_transition_batch(cmd_buf_info, scratch_buffer, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buf_info);
		_acceleration_structure_uav_barrier(cmd_buf_info, as_info);
	}

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
	desc.Inputs = _acceleration_structure_inputs(as_info, p_instance_count, instance_buffer->gpu_virtual_address + p_instance_offset, update);
	desc.DestAccelerationStructureData = as_info->gpu_virtual_address;
	desc.SourceAccelerationStructureData = update ? as_info->gpu_virtual_address : 0;
	desc.ScratchAccelerationStructureData = _acceleration_structure_scratch_address(scratch_buffer, p_scratch_offset);
	cmd_buf_info->cmd_list_4->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);

	_acceleration_structure_uav_barrier(cmd_buf_info, as_info);
	if (!barrier_capabilities.enhanced_barriers_supported && cmd_buf_info->list_type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
		// Flush/invalidate graphics shader-read caches after a TLAS build so pixel/vertex ray queries
		// on the same direct list see the new structure (a UAV barrier alone synchronizes compute/RT
		// reads but can leave graphics SRV caches stale).
		_resource_transition_batch(cmd_buf_info, scratch_buffer, 0, 1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_resource_transitions_flush(cmd_buf_info);
	}
}

void RenderingDeviceDriverD3D12::command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) {
	// GodotNext: d3d12_rt_pipelines (#121). The global root signature is the compute root signature.
	_command_check_descriptor_sets(p_cmd_buffer);
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const RaytracingPipelineInfo *info = (const RaytracingPipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL(info);
	ERR_FAIL_COND_MSG(info->collection, "A D3D12 raytracing pipeline library cannot be bound.");
	cmd_buf_info->cmd_list_4->SetPipelineState1(info->state_object.Get());
	// The state object replaced whichever pipeline state was set.
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
	if (cmd_buf_info->compute_root_signature_crc != info->root_signature_crc) {
		cmd_buf_info->cmd_list->SetComputeRootSignature(info->root_signature.Get());
		cmd_buf_info->compute_root_signature_crc = info->root_signature_crc;
	}
}

void RenderingDeviceDriverD3D12::command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	// GodotNext: d3d12_rt_pipelines (#121). Ray-tracing stages see the global (compute) root signature's bindings.
	command_bind_compute_uniform_sets(p_cmd_buffer, VectorView<UniformSetID>(p_uniform_set), p_shader, p_set_index, 1, 0);
}

// GodotNext: d3d12_rt_pipelines (#121)
D3D12_DISPATCH_RAYS_DESC RenderingDeviceDriverD3D12::_dispatch_rays_desc(const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) const {
	auto address = [](const ShaderBindingTable &p_sbt) -> D3D12_GPU_VIRTUAL_ADDRESS {
		const BufferInfo *buffer = (const BufferInfo *)p_sbt.buffer.id;
		return buffer != nullptr ? buffer->gpu_virtual_address + p_sbt.offset : 0;
	};
	D3D12_DISPATCH_RAYS_DESC desc = {};
	desc.RayGenerationShaderRecord.StartAddress = address(p_raygen_sbt);
	desc.RayGenerationShaderRecord.SizeInBytes = p_raygen_sbt.size;
	desc.MissShaderTable.StartAddress = address(p_miss_sbt);
	desc.MissShaderTable.SizeInBytes = p_miss_sbt.size;
	desc.MissShaderTable.StrideInBytes = p_miss_sbt.stride;
	desc.HitGroupTable.StartAddress = address(p_hit_sbt);
	desc.HitGroupTable.SizeInBytes = p_hit_sbt.size;
	desc.HitGroupTable.StrideInBytes = p_hit_sbt.stride;
	desc.Width = p_width;
	desc.Height = p_height;
	desc.Depth = p_depth;
	DEV_ASSERT(desc.RayGenerationShaderRecord.StartAddress % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT == 0);
	DEV_ASSERT(desc.MissShaderTable.StartAddress % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT == 0);
	DEV_ASSERT(desc.HitGroupTable.StartAddress % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT == 0);
	DEV_ASSERT(desc.MissShaderTable.StrideInBytes % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT == 0 && desc.HitGroupTable.StrideInBytes % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT == 0);
	return desc;
}

// GodotNext: d3d12_rt_pipelines (#121). Legacy barriers: shader tables are read in NON_PIXEL_SHADER_RESOURCE. With
// enhanced barriers the render graph synchronizes them.
void RenderingDeviceDriverD3D12::_shader_binding_tables_transition(CommandBufferInfo *p_cmd_buf_info, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt) {
	for (const ShaderBindingTable *sbt : { &p_raygen_sbt, &p_miss_sbt, &p_hit_sbt }) {
		if (sbt->buffer) {
			_resource_transition_batch(p_cmd_buf_info, (BufferInfo *)sbt->buffer.id, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
	}
}

void RenderingDeviceDriverD3D12::command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	// GodotNext: d3d12_rt_pipelines (#121)
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_shader_binding_tables_transition(cmd_buf_info, p_raygen_sbt, p_miss_sbt, p_hit_sbt);
		_resource_transitions_flush(cmd_buf_info);
	}
	const D3D12_DISPATCH_RAYS_DESC desc = _dispatch_rays_desc(p_raygen_sbt, p_miss_sbt, p_hit_sbt, p_width, p_height, p_depth);
	cmd_buf_info->cmd_list_4->DispatchRays(&desc);
}

// GodotNext: d3d12_rt_pipelines (#121). ExecuteIndirect's DispatchRays reads a whole D3D12_DISPATCH_RAYS_DESC, shader
// tables included, but the indirect trace's buffer holds only the launch size. So each indirect trace takes a slot of
// this command buffer's argument buffers: the tables' part is written on the CPU into an upload buffer and copied in,
// then the launch size is copied in from the trace's buffer, and ExecuteIndirect reads the slot. The render graph has
// made the launch size readable as an indirect argument; for the copy it is made a copy source here and back after.
void RenderingDeviceDriverD3D12::command_trace_rays_indirect(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, BufferID p_indirect_buffer, uint64_t p_offset) {
	static_assert(offsetof(D3D12_DISPATCH_RAYS_DESC, Height) == offsetof(D3D12_DISPATCH_RAYS_DESC, Width) + sizeof(UINT) && offsetof(D3D12_DISPATCH_RAYS_DESC, Depth) == offsetof(D3D12_DISPATCH_RAYS_DESC, Height) + sizeof(UINT));
	static_assert(sizeof(D3D12_DISPATCH_RAYS_DESC) <= DISPATCH_RAYS_ARGUMENT_STRIDE);
	constexpr uint64_t launch_size_offset = offsetof(D3D12_DISPATCH_RAYS_DESC, Width);
	static_assert(launch_size_offset + RDRTPipeline::INDIRECT_COMMAND_SIZE <= sizeof(D3D12_DISPATCH_RAYS_DESC));

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *launch_buffer = (BufferInfo *)p_indirect_buffer.id;
	ERR_FAIL_NULL(launch_buffer);
	ERR_FAIL_COND_MSG(!raytracing_pipeline_caps.trace_rays_indirect, "This D3D12 device has no indirect trace (SUPPORTS_RAYTRACING_TRACE_RAYS_INDIRECT).");
	ID3D12CommandSignature *signature = _get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS, 0, 1);
	ERR_FAIL_NULL(signature);

	const uint32_t chunk_index = cmd_buf_info->dispatch_rays_arguments_used / DISPATCH_RAYS_ARGUMENTS_PER_CHUNK;
	if (chunk_index >= cmd_buf_info->dispatch_rays_arguments.size()) {
		CommandBufferInfo::DispatchRaysArguments chunk;
		const uint64_t chunk_size = uint64_t(DISPATCH_RAYS_ARGUMENT_STRIDE) * DISPATCH_RAYS_ARGUMENTS_PER_CHUNK;
		chunk.upload = buffer_create(chunk_size, BUFFER_USAGE_TRANSFER_FROM_BIT, MEMORY_ALLOCATION_TYPE_CPU, 0);
		ERR_FAIL_COND(!chunk.upload);
		chunk.upload_ptr = buffer_map(chunk.upload);
		chunk.arguments = buffer_create(chunk_size, BUFFER_USAGE_TRANSFER_TO_BIT | BUFFER_USAGE_INDIRECT_BIT, MEMORY_ALLOCATION_TYPE_GPU, 0);
		if (chunk.upload_ptr == nullptr || !chunk.arguments) {
			if (chunk.arguments) {
				buffer_free(chunk.arguments);
			}
			buffer_unmap(chunk.upload);
			buffer_free(chunk.upload);
			ERR_FAIL_MSG("Couldn't create the arguments of a D3D12 indirect trace.");
		}
		cmd_buf_info->dispatch_rays_arguments.push_back(chunk);
	}
	CommandBufferInfo::DispatchRaysArguments &chunk = cmd_buf_info->dispatch_rays_arguments[chunk_index];
	const uint64_t slot = uint64_t(cmd_buf_info->dispatch_rays_arguments_used % DISPATCH_RAYS_ARGUMENTS_PER_CHUNK) * DISPATCH_RAYS_ARGUMENT_STRIDE;
	cmd_buf_info->dispatch_rays_arguments_used++;

	const D3D12_DISPATCH_RAYS_DESC desc = _dispatch_rays_desc(p_raygen_sbt, p_miss_sbt, p_hit_sbt, 0, 0, 0);
	memcpy(chunk.upload_ptr + slot, &desc, launch_size_offset);
	BufferInfo *upload = (BufferInfo *)chunk.upload.id;
	BufferInfo *arguments = (BufferInfo *)chunk.arguments.id;

	if (barrier_capabilities.enhanced_barriers_supported) {
		D3D12_BUFFER_BARRIER barriers[2] = {};
		barriers[0].SyncBefore = chunk.accessed ? D3D12_BARRIER_SYNC_EXECUTE_INDIRECT : D3D12_BARRIER_SYNC_NONE;
		barriers[0].SyncAfter = D3D12_BARRIER_SYNC_COPY;
		barriers[0].AccessBefore = chunk.accessed ? D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT : D3D12_BARRIER_ACCESS_NO_ACCESS;
		barriers[0].AccessAfter = D3D12_BARRIER_ACCESS_COPY_DEST;
		barriers[0].pResource = arguments->resource;
		barriers[0].Offset = 0;
		barriers[0].Size = UINT64_MAX;
		barriers[1].SyncBefore = D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
		barriers[1].SyncAfter = D3D12_BARRIER_SYNC_COPY;
		barriers[1].AccessBefore = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
		barriers[1].AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
		barriers[1].pResource = launch_buffer->resource;
		barriers[1].Offset = 0;
		barriers[1].Size = UINT64_MAX;
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_BUFFER;
		group.NumBarriers = 2;
		group.pBufferBarriers = barriers;
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	} else {
		_shader_binding_tables_transition(cmd_buf_info, p_raygen_sbt, p_miss_sbt, p_hit_sbt);
		_resource_transition_batch(cmd_buf_info, arguments, 0, 1, D3D12_RESOURCE_STATE_COPY_DEST);
		_resource_transition_batch(cmd_buf_info, launch_buffer, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->CopyBufferRegion(arguments->resource, slot, upload->resource, slot, launch_size_offset);
	cmd_buf_info->cmd_list->CopyBufferRegion(arguments->resource, slot + launch_size_offset, launch_buffer->resource, p_offset, RDRTPipeline::INDIRECT_COMMAND_SIZE);

	if (barrier_capabilities.enhanced_barriers_supported) {
		D3D12_BUFFER_BARRIER barriers[2] = {};
		barriers[0].SyncBefore = D3D12_BARRIER_SYNC_COPY;
		barriers[0].SyncAfter = D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
		barriers[0].AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
		barriers[0].AccessAfter = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
		barriers[0].pResource = arguments->resource;
		barriers[0].Offset = 0;
		barriers[0].Size = UINT64_MAX;
		// Back to what the render graph made it.
		barriers[1].SyncBefore = D3D12_BARRIER_SYNC_COPY;
		barriers[1].SyncAfter = D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
		barriers[1].AccessBefore = D3D12_BARRIER_ACCESS_COPY_SOURCE;
		barriers[1].AccessAfter = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
		barriers[1].pResource = launch_buffer->resource;
		barriers[1].Offset = 0;
		barriers[1].Size = UINT64_MAX;
		D3D12_BARRIER_GROUP group = {};
		group.Type = D3D12_BARRIER_TYPE_BUFFER;
		group.NumBarriers = 2;
		group.pBufferBarriers = barriers;
		cmd_buf_info->cmd_list_7->Barrier(1, &group);
	} else {
		_resource_transition_batch(cmd_buf_info, arguments, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}
	chunk.accessed = true;

	cmd_buf_info->cmd_list->ExecuteIndirect(signature, 1, arguments->resource, slot, nullptr, 0);
}

/*****************/
/**** QUERIES ****/
/*****************/

// ----- TIMESTAMP -----

RDD::QueryPoolID RenderingDeviceDriverD3D12::timestamp_query_pool_create(uint32_t p_query_count) {
	ComPtr<ID3D12QueryHeap> query_heap;
	{
		D3D12_QUERY_HEAP_DESC qh_desc = {};
		qh_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qh_desc.Count = p_query_count;
		qh_desc.NodeMask = 0;
		HRESULT res = device->CreateQueryHeap(&qh_desc, IID_PPV_ARGS(query_heap.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), QueryPoolID(), "CreateQueryHeap failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	ComPtr<D3D12MA::Allocation> results_buffer_allocation;
	{
		D3D12MA::ALLOCATION_DESC allocation_desc = {};
		allocation_desc.HeapType = D3D12_HEAP_TYPE_READBACK;

		CD3DX12_RESOURCE_DESC resource_desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t) * p_query_count);

		ComPtr<ID3D12Resource> results_buffer;
		HRESULT res = allocator->CreateResource(
				&allocation_desc,
				&resource_desc,
				D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr,
				results_buffer_allocation.GetAddressOf(),
				IID_PPV_ARGS(results_buffer.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), QueryPoolID(), "D3D12MA::CreateResource failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Bookkeep.

	TimestampQueryPoolInfo *tqp_info = VersatileResource::allocate<TimestampQueryPoolInfo>(resources_allocator);
	tqp_info->query_heap = query_heap;
	tqp_info->query_count = p_query_count;
	tqp_info->results_buffer_allocation = results_buffer_allocation;

	return RDD::QueryPoolID(tqp_info);
}

void RenderingDeviceDriverD3D12::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;
	VersatileResource::free(resources_allocator, tqp_info);
}

void RenderingDeviceDriverD3D12::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;

	ID3D12Resource *results_buffer = tqp_info->results_buffer_allocation->GetResource();

	void *results_buffer_data = nullptr;
	results_buffer->Map(0, &VOID_RANGE, &results_buffer_data);
	memcpy(r_results, results_buffer_data, sizeof(uint64_t) * p_query_count);
	results_buffer->Unmap(0, &VOID_RANGE);
}

uint64_t RenderingDeviceDriverD3D12::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result / (double)device_limits.timestamp_frequency * 1000000000.0;
}

void RenderingDeviceDriverD3D12::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
}

void RenderingDeviceDriverD3D12::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;
	ID3D12Resource *results_buffer = tqp_info->results_buffer_allocation->GetResource();
	cmd_buf_info->cmd_list->EndQuery(tqp_info->query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, p_index);
	cmd_buf_info->cmd_list->ResolveQueryData(tqp_info->query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, p_index, 1, results_buffer, p_index * sizeof(uint64_t));
}

void RenderingDeviceDriverD3D12::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
#ifdef PIX_ENABLED
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	PIXBeginEvent(cmd_buf_info->cmd_list.Get(), p_color.to_argb32(), p_label_name);
#endif
}

void RenderingDeviceDriverD3D12::command_end_label(CommandBufferID p_cmd_buffer) {
#ifdef PIX_ENABLED
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	PIXEndEvent(cmd_buf_info->cmd_list.Get());
#endif
}

void RenderingDeviceDriverD3D12::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
	// TODO: Implement via DRED.
}

/********************/
/**** SUBMISSION ****/
/********************/

void RenderingDeviceDriverD3D12::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	frame_idx = p_frame_index;
	frames[frame_idx].descriptor_allocation_count = 0;

	frames_drawn = p_frames_drawn;
	allocator->SetCurrentFrameIndex(p_frames_drawn);

#ifdef DEBUG_ENABLED
	// GodotNext: d3d12_dxr (#118). Test hook for the device-removed path: with
	// GODOT_D3D12_REMOVE_DEVICE_AT_FRAME=<n>, ID3D12Device5::RemoveDevice runs when frame n begins, and the next
	// fence wait or Present reports the removal.
	static const int64_t remove_device_at_frame = OS::get_singleton()->get_environment("GODOT_D3D12_REMOVE_DEVICE_AT_FRAME").to_int();
	if (remove_device_at_frame > 0 && (int64_t)p_frames_drawn == remove_device_at_frame && device_5) {
		print_line(vformat("D3D12: removing the device at frame %d (GODOT_D3D12_REMOVE_DEVICE_AT_FRAME).", remove_device_at_frame));
		device_5->RemoveDevice();
	}
#endif

	segment_begun = true;
}

void RenderingDeviceDriverD3D12::end_segment() {
	FrameInfo &f = frames[frame_idx];

	// Free leftover descriptors.
	if (f.descriptor_allocation_count < f.descriptor_allocations.size()) {
		MutexLock lock(resource_descriptor_heap_mutex);

		for (uint32_t i = f.descriptor_allocation_count; i < f.descriptor_allocations.size(); i++) {
			resource_descriptor_heap.free(f.descriptor_allocations[i]);
		}

		f.descriptor_allocations.resize(f.descriptor_allocation_count);
	}

	segment_begun = false;
}

/**************/
/**** MISC ****/
/**************/

void RenderingDeviceDriverD3D12::_set_object_name(ID3D12Object *p_object, String p_object_name) {
	ERR_FAIL_NULL(p_object);
	int name_len = p_object_name.size();
	WCHAR *name_w = (WCHAR *)alloca(sizeof(WCHAR) * (name_len + 1));
	MultiByteToWideChar(CP_UTF8, 0, p_object_name.utf8().get_data(), -1, name_w, name_len);
	p_object->SetName(name_w);
}

void RenderingDeviceDriverD3D12::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			if (tex_info->owner_info.allocation) {
				_set_object_name(tex_info->resource, p_name);
			}
		} break;
		case OBJECT_TYPE_SAMPLER: {
		} break;
		case OBJECT_TYPE_BUFFER: {
			const BufferInfo *buf_info = (const BufferInfo *)p_driver_id.id;
			_set_object_name(buf_info->resource, p_name);
		} break;
		case OBJECT_TYPE_SHADER: {
			const ShaderInfo *shader_info_in = (const ShaderInfo *)p_driver_id.id;
			_set_object_name(shader_info_in->root_signature.Get(), p_name);
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			// Descriptor heaps are suballocated from bigger heaps and can therefore not be given unique names.
		} break;
		case OBJECT_TYPE_PIPELINE: {
			const PipelineInfo *pipeline_info = (const PipelineInfo *)p_driver_id.id;
			_set_object_name(pipeline_info->pso.Get(), p_name);
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}
}

uint64_t RenderingDeviceDriverD3D12::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	switch (p_type) {
		case DRIVER_RESOURCE_LOGICAL_DEVICE: {
			return (uint64_t)device.Get();
		}
		case DRIVER_RESOURCE_PHYSICAL_DEVICE: {
			return (uint64_t)adapter.Get();
		}
		case DRIVER_RESOURCE_TOPMOST_OBJECT: {
			return 0;
		}
		case DRIVER_RESOURCE_COMMAND_QUEUE: {
			const CommandQueueInfo *cmd_queue_info = (const CommandQueueInfo *)p_driver_id.id;
			return (uint64_t)cmd_queue_info->d3d_queue.Get();
		}
		case DRIVER_RESOURCE_QUEUE_FAMILY: {
			return 0;
		}
		case DRIVER_RESOURCE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			if (tex_info->main_texture) {
				tex_info = tex_info->main_texture;
			}
			return (uint64_t)tex_info->resource;
		} break;
		case DRIVER_RESOURCE_TEXTURE_VIEW: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->resource;
		}
		case DRIVER_RESOURCE_TEXTURE_DATA_FORMAT: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->desc.Format;
		}
		case DRIVER_RESOURCE_SAMPLER:
		case DRIVER_RESOURCE_UNIFORM_SET:
			return 0;
		case DRIVER_RESOURCE_BUFFER: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->resource;
		} break;
		case DRIVER_RESOURCE_COMPUTE_PIPELINE:
		case DRIVER_RESOURCE_RENDER_PIPELINE: {
			return p_driver_id.id;
		}
		default: {
			return 0;
		}
	}
}

// GodotNext: pu_dlss_d3d12 (#119).
uint64_t RenderingDeviceDriverD3D12::command_buffer_get_native_handle(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL_V(cmd_buf_info, 0);
	return (uint64_t)cmd_buf_info->cmd_list.Get();
}

void RenderingDeviceDriverD3D12::command_buffer_invalidate_cached_state(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(cmd_buf_info);
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->graphics_root_signature_crc = 0;
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->compute_root_signature_crc = 0;
	cmd_buf_info->pending_dyn_params = true;
	cmd_buf_info->descriptor_heaps_set = false;
}

Error RenderingDeviceDriverD3D12::texture_get_native_info(TextureID p_texture, TextureNativeInfo &r_info) {
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
	ERR_FAIL_NULL_V(tex_info, ERR_INVALID_PARAMETER);
	const TextureInfo *owner_tex = tex_info->main_texture ? tex_info->main_texture : tex_info;

	r_info = {};
	r_info.image = (uint64_t)owner_tex->resource;
	r_info.view = (uint64_t)tex_info->resource;
	r_info.format = (uint64_t)tex_info->desc.Format;
	if ((owner_tex->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		r_info.aspect.set_flag(TEXTURE_ASPECT_DEPTH_BIT);
		if (format_get_plane_count(owner_tex->format) > 1) {
			r_info.aspect.set_flag(TEXTURE_ASPECT_STENCIL_BIT);
		}
	} else {
		r_info.aspect.set_flag(TEXTURE_ASPECT_COLOR_BIT);
	}
	r_info.base_mipmap = tex_info->base_mip;
	r_info.mipmap_count = tex_info->mipmaps;
	r_info.base_layer = tex_info->base_layer;
	r_info.layer_count = tex_info->layers;
	r_info.width = MAX(1u, static_cast<uint32_t>(owner_tex->desc.Width >> r_info.base_mipmap));
	r_info.height = MAX(1u, static_cast<uint32_t>(owner_tex->desc.Height >> r_info.base_mipmap));
	return OK;
}

uint64_t RenderingDeviceDriverD3D12::get_total_memory_used() {
	D3D12MA::Budget local_budget;
	D3D12MA::Budget non_local_budget;
	allocator->GetBudget(&local_budget, &non_local_budget);

	return local_budget.Stats.AllocationBytes + non_local_budget.Stats.AllocationBytes;
}

uint64_t RenderingDeviceDriverD3D12::get_lazily_memory_used() {
	return 0;
}

uint64_t RenderingDeviceDriverD3D12::limit_get(Limit p_limit) {
	uint64_t safe_unbounded = ((uint64_t)1 << 30);
	// GodotNext: rq_substrate (#22), d3d12_dxr (#118). The AS limits are 0 without ray query rather than
	// the default's 1 << 30.
	uint64_t acceleration_structure_value = 0;
	if (acceleration_structure_limit_get(p_limit, acceleration_structure_limits, acceleration_structure_value)) {
		return acceleration_structure_value;
	}
	// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). 0 while mesh shaders are off.
	uint64_t mesh_shader_value = 0;
	if (mesh_shader_limit_get(p_limit, d3d12_mesh_shader_limits(mesh_shader_caps.mesh), mesh_shader_value)) {
		return mesh_shader_value;
	}
	switch (p_limit) {
		// GodotNext: rd_bindless (#176)
		case LIMIT_MAX_BINDLESS_TEXTURES:
		case LIMIT_MAX_BINDLESS_STORAGE_BUFFERS:
			return has_feature(SUPPORTS_BINDLESS) ? RenderingShaderContainerD3D12::BINDLESS_RESOURCE_RANGE_SIZE : 0;
		case LIMIT_MAX_BINDLESS_SAMPLERS:
			return has_feature(SUPPORTS_BINDLESS) ? RenderingShaderContainerD3D12::BINDLESS_SAMPLER_RANGE_SIZE : 0;
		// GodotNext: d3d12_rt_pipelines (#121). No shader execution reordering on D3D12.
		case LIMIT_RAYTRACING_REORDER_EXTENSIONS:
			return 0;
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return safe_unbounded;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_1D:
			return D3D12_REQ_TEXTURE1D_U_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_2D:
			return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_3D:
			return D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
			return D3D12_REQ_TEXTURECUBE_DIMENSION;
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
			return device_limits.max_srvs_per_shader_stage;
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return 65536;
		// GodotNext: vsm_max_storage_buffer_range (#306). D3D12 raw/structured storage buffers support 32-bit byte offsets up to 2 GiB.
		case LIMIT_MAX_STORAGE_BUFFER_RANGE:
			return uint64_t(1) << 31;
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_X:
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_Y:
			return 16384; // Based on max. texture size. Maybe not correct.
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return D3D12_CS_THREAD_GROUP_MAX_X;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return D3D12_CS_THREAD_GROUP_MAX_Y;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return D3D12_CS_THREAD_GROUP_MAX_Z;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return D3D12_CS_TGSM_REGISTER_COUNT * sizeof(float);
		case LIMIT_SUBGROUP_SIZE:
		// Note in min/max. Shader model 6.6 supports it (see https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_WaveSize.html),
		// but at this time I don't know the implications on the transpilation to DXIL, etc.
		case LIMIT_SUBGROUP_MIN_SIZE:
		case LIMIT_SUBGROUP_MAX_SIZE:
			return subgroup_capabilities.size;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return subgroup_capabilities.supported_stages_flags_rd();
		case LIMIT_SUBGROUP_OPERATIONS:
			return subgroup_capabilities.supported_operations_flags_rd();
		case LIMIT_MAX_SHADER_VARYINGS:
			return MIN(D3D12_VS_OUTPUT_REGISTER_COUNT, D3D12_PS_INPUT_REGISTER_COUNT);
		default: {
#ifdef DEV_ENABLED
			WARN_PRINT("Returning maximum value for unknown limit " + itos(p_limit) + ".");
#endif
			return safe_unbounded;
		}
	}
}

uint64_t RenderingDeviceDriverD3D12::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_HONORS_PIPELINE_BARRIERS:
			return barrier_capabilities.enhanced_barriers_supported;
		case API_TRAIT_SHADER_CHANGE_INVALIDATION:
			return (uint64_t)SHADER_CHANGE_INVALIDATION_ALL_OR_NONE_ACCORDING_TO_LAYOUT_HASH;
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
		case API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP:
			return D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
		case API_TRAIT_SECONDARY_VIEWPORT_SCISSOR:
			return false;
		case API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE:
			return false;
		case API_TRAIT_TEXTURE_CLEARS_WITH_COPY_ENGINE:
			return false;
		case API_TRAIT_USE_GENERAL_IN_COPY_QUEUES:
			return true;
		case API_TRAIT_BUFFERS_REQUIRE_TRANSITIONS:
			return !barrier_capabilities.enhanced_barriers_supported;
		// GodotNext: d3d12_dxr (#118)
		case API_TRAIT_ACCELERATION_STRUCTURE_INSTANCE_SIZE:
			return D3D12_ACCELERATION_STRUCTURE_INSTANCE_SIZE;
		case API_TRAIT_TEXTURE_OUTPUTS_REQUIRE_CLEARS:
			return true;
		// GodotNext: d3d12_rt_pipelines (#121). Shader identifiers, record and table alignments.
		case API_TRAIT_SHADER_GROUP_HANDLE_SIZE:
			return D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
		case API_TRAIT_SHADER_GROUP_HANDLE_ALIGNMENT:
			return D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;
		case API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT:
			return D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverD3D12::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return shader_capabilities.native_16bit_ops;
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			return true;
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			return shader_capabilities.buffer_device_address_supported();
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
			return true;
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return false;
		case SUPPORTS_POINT_SIZE:
			return false;
		case SUPPORTS_HDR_OUTPUT:
			return true;
		case SUPPORTS_GPU_MAPPABLE_BUFFER:
			return misc_features_support.uma_supported || misc_features_support.gpu_upload_heap_supported;
		// GodotNext: async_compute (#174). The async queue is a D3D12_COMMAND_LIST_TYPE_COMPUTE queue that
		// waits on and signals the driver's fence semaphores. It needs enhanced barriers: the render
		// graph places the async lists' barriers by queue, while the legacy resource-state path tracks
		// states inside the driver per command list, which this does not cover yet.
		case SUPPORTS_ASYNC_COMPUTE:
			return barrier_capabilities.enhanced_barriers_supported;
		// GodotNext: rd_atomics64 (#175). Shader Model 6.6 + OPTIONS1/9/11 device capabilities paired with a
		// Mesa NIR-to-DXIL library that emits 64-bit atomics (25.3.1-gn5 or later).
		case SUPPORTS_BUFFER_INT64_ATOMICS:
			return RenderingShaderContainerD3D12::is_int64_atomics_supported() &&
					shader_capabilities.shader_model >= D3D_SHADER_MODEL(RenderingShaderContainerD3D12::INT64_ATOMICS_SHADER_MODEL) &&
					int64_atomics_capabilities.int64_shader_ops &&
					int64_atomics_capabilities.descriptor_heap_resource_supported;
		case SUPPORTS_IMAGE_INT64_ATOMICS:
			return has_feature(SUPPORTS_BUFFER_INT64_ATOMICS) && int64_atomics_capabilities.typed_resource_supported;
		case SUPPORTS_INT64_ATOMIC_ARITH:
			return has_feature(SUPPORTS_BUFFER_INT64_ATOMICS) && int64_atomics_capabilities.group_shared_supported;
		// GodotNext: rd_bindless (#176)
		case SUPPORTS_BINDLESS:
			return bindless_capabilities.supported && bindless_capabilities.resource_descriptors >= RDBindless::MIN_SLOTS && bindless_capabilities.sampler_descriptors >= RDBindless::MIN_SAMPLER_SLOTS;
		// GodotNext: d3d12_dxr (#118). DXR 1.1 inline ray tracing; RT pipelines are #121.
		case SUPPORTS_RAY_QUERY:
			return ray_query_caps.ray_query;
		case SUPPORTS_RAY_QUERY_HARDWARE:
			return ray_query_caps.ray_query && ray_query_caps.hardware;
		// GodotNext: d3d12_rt_pipelines (#121). No shader execution reordering: DXIL's HitObject (shader model 6.9) is
		// not in the Mesa NIR library (plan §21.1).
		case SUPPORTS_RAYTRACING_PIPELINE:
			return raytracing_pipeline_caps.pipeline;
		case SUPPORTS_RAYTRACING_PIPELINE_LIBRARY:
			return raytracing_pipeline_caps.library;
		case SUPPORTS_RAYTRACING_TRACE_RAYS_INDIRECT:
			return raytracing_pipeline_caps.trace_rays_indirect;
		// GodotNext: rd_indirect_count (#177). ExecuteIndirect takes a count buffer. firstInstance reaches
		// gl_InstanceIndex only through SV_StartInstanceLocation, in shaders compiled with base_instance_native.
		case SUPPORTS_DRAW_INDIRECT_COUNT:
			return true;
		case SUPPORTS_DRAW_INDIRECT_FIRST_INSTANCE:
			return shader_capabilities.base_instance_native_supported();
		// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). Mesh shader tier 1 and a Mesa NIR library that
		// translates task and mesh stages (25.3.1-gn4 or later).
		case SUPPORTS_MESH_SHADER:
			return mesh_shader_caps.mesh;
		case SUPPORTS_MESH_SHADER_INDIRECT:
			return mesh_shader_caps.indirect;
		default:
			return false;
	}
}

// GodotNext: d3d12_dxr (#118)
String RenderingDeviceDriverD3D12::get_driver_version_key() const {
	return format_d3d12_driver_version_key(adapter_vendor_id, adapter_device_id, adapter_driver_version);
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverD3D12::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverD3D12::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverD3D12::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverD3D12::get_api_name() const {
	return "D3D12";
}

String RenderingDeviceDriverD3D12::get_api_version() const {
	return vformat("%d_%d", feature_level / 10, feature_level % 10);
}

String RenderingDeviceDriverD3D12::get_pipeline_cache_uuid() const {
	return pipeline_cache_id;
}

const RDD::Capabilities &RenderingDeviceDriverD3D12::get_capabilities() const {
	return device_capabilities;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverD3D12::get_shader_container_format() const {
	return shader_container_format;
}

bool RenderingDeviceDriverD3D12::is_composite_alpha_supported(CommandQueueID p_queue) const {
	if (has_comp_alpha.has((uint64_t)p_queue.id)) {
		return has_comp_alpha[(uint64_t)p_queue.id];
	}
	return false;
}

/******************/

RenderingDeviceDriverD3D12::RenderingDeviceDriverD3D12(RenderingContextDriverD3D12 *p_context_driver) {
	DEV_ASSERT(p_context_driver != nullptr);

	this->context_driver = p_context_driver;
}

RenderingDeviceDriverD3D12::~RenderingDeviceDriverD3D12() {
	D3D12Hooks::call_device_destroying_callback(device.Get());

	rtv_descriptor_heap_pool.free(null_rtv_alloc);

	{
		MutexLock lock(resource_descriptor_heap_mutex);

		for (FrameInfo &f : frames) {
			for (DescriptorHeap::Allocation &alloc : f.descriptor_allocations) {
				resource_descriptor_heap.free(alloc);
			}
		}

		bindless_resource_reservation.finalize(resource_descriptor_heap); // GodotNext: rd_bindless (#176).
	}

	{
		MutexLock lock(sampler_descriptor_heap_mutex);
		bindless_sampler_reservation.finalize(sampler_descriptor_heap); // GodotNext: rd_bindless (#176).
	}

	if (D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->cleanup_device();
	}

	glsl_type_singleton_decref();
}

bool RenderingDeviceDriverD3D12::is_in_developer_mode() {
	HKEY hkey = nullptr;
	LSTATUS result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AppModelUnlock", 0, KEY_READ, &hkey);
	if (result != ERROR_SUCCESS) {
		return false;
	}

	DWORD value = 0;
	DWORD dword_size = sizeof(DWORD);
	result = RegQueryValueExW(hkey, L"AllowDevelopmentWithoutDevLicense", nullptr, nullptr, (PBYTE)&value, &dword_size);
	RegCloseKey(hkey);

	if (result != ERROR_SUCCESS) {
		return false;
	}

	return (value != 0);
}

Error RenderingDeviceDriverD3D12::_initialize_device() {
	HRESULT res;

	if (is_in_developer_mode()) {
		typedef HRESULT(WINAPI * PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES)(_In_ UINT, _In_count_(NumFeatures) const IID *, _In_opt_count_(NumFeatures) void *, _In_opt_count_(NumFeatures) UINT *);
		PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES d3d_D3D12EnableExperimentalFeatures = (PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12EnableExperimentalFeatures");
		ERR_FAIL_NULL_V(d3d_D3D12EnableExperimentalFeatures, ERR_CANT_CREATE);

		UUID experimental_features[] = { D3D12ExperimentalShaderModels };
		d3d_D3D12EnableExperimentalFeatures(1, experimental_features, nullptr, nullptr);
	}

	D3D_FEATURE_LEVEL requested_feature_level = D3D_FEATURE_LEVEL_11_0;
	// Override the adapter and feature level if needed by the XR backend.
	if (D3D12Hooks::get_singleton() != nullptr) {
		const LUID adapter_luid = D3D12Hooks::get_singleton()->get_adapter_luid();
		requested_feature_level = D3D12Hooks::get_singleton()->get_feature_level();
		ComPtr<IDXGIAdapter1> desired_adapter;
		for (UINT adapter_index = 0;; adapter_index++) {
			// EnumAdapters1 will fail with DXGI_ERROR_NOT_FOUND when there are no more adapters to
			// enumerate.
			if (context_driver->dxgi_factory_get()->EnumAdapters1(adapter_index, desired_adapter.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) {
				break;
			}
			DXGI_ADAPTER_DESC1 desc;
			desired_adapter->GetDesc1(&desc);
			if (!memcmp(&desc.AdapterLuid, &adapter_luid, sizeof(LUID))) {
				break;
			}
		}
		ERR_FAIL_NULL_V(desired_adapter, ERR_CANT_CREATE);
		adapter = desired_adapter;
	}

	ID3D12DeviceFactory *device_factory = context_driver->device_factory_get();
	if (device_factory != nullptr) {
		res = device_factory->CreateDevice(adapter.Get(), requested_feature_level, IID_PPV_ARGS(device.GetAddressOf()));
	} else {
		PFN_D3D12_CREATE_DEVICE d3d_D3D12CreateDevice = (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12CreateDevice");
		ERR_FAIL_NULL_V(d3d_D3D12CreateDevice, ERR_CANT_CREATE);

		res = d3d_D3D12CreateDevice(adapter.Get(), requested_feature_level, IID_PPV_ARGS(device.GetAddressOf()));
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12CreateDevice failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	if (D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->set_device(device.Get());
	}
	D3D12Hooks::call_device_created_callback(device.Get());

	if (context_driver->use_validation_layers()) {
		ComPtr<ID3D12InfoQueue> info_queue;
		res = device.As(&info_queue);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

#if CUSTOM_INFO_QUEUE_ENABLED
		ComPtr<ID3D12InfoQueue1> info_queue_1;
		device.As(&info_queue_1);
		if (info_queue_1) {
			// Custom printing supported (added in Windows 10 Release Preview build 20236). Even if the callback cookie is unused, it seems the
			// argument is not optional and the function will fail if it's not specified.
			DWORD callback_cookie;
			info_queue_1->SetMuteDebugOutput(TRUE);
			// GodotNext: d3d12_debug_messages (#268). SetMuteDebugOutput(TRUE) suppresses
			// FLAG_NONE callbacks in the Agility SDK debug layer, so register with IGNORE_FILTERS
			// and apply the mute list directly in _debug_message_func().
			res = info_queue_1->RegisterMessageCallback(&_debug_message_func, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, nullptr, &callback_cookie);
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
			print_line("D3D12: Debug layer messages go to the log.");
		} else
#endif
		{
			// GodotNext: d3d12_debug_messages (#268). Say so, since a validation log then shows none.
			print_line("D3D12: Debug layer messages go to the debugger output only (ID3D12InfoQueue1 is unavailable).");
			// Rely on D3D12's own debug printing.
			if (Engine::get_singleton()->is_abort_on_gpu_errors_enabled()) {
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
			}
		}

		D3D12_MESSAGE_SEVERITY severities_to_mute[] = {
			D3D12_MESSAGE_SEVERITY_INFO,
		};

		D3D12_MESSAGE_ID messages_to_mute[] = {
			D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
			D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
			// These happen due to how D3D12MA manages buffers; seems benign.
			D3D12_MESSAGE_ID_HEAP_ADDRESS_RANGE_HAS_NO_RESOURCE,
			D3D12_MESSAGE_ID_HEAP_ADDRESS_RANGE_INTERSECTS_MULTIPLE_BUFFERS,
			// Seemingly a false positive.
			D3D12_MESSAGE_ID_DATA_STATIC_WHILE_SET_AT_EXECUTE_DESCRIPTOR_INVALID_DATA_CHANGE,
			// Agility SDK 1.714+ optimization hint (D3D12_MESSAGE_ID_NON_OPTIMAL_BARRIER_ONLY_EXECUTE_COMMAND_LISTS)
			// emitted on Godot's startup/shutdown barrier-only setup command lists.
			static_cast<D3D12_MESSAGE_ID>(1356),
		};

		D3D12_INFO_QUEUE_FILTER filter = {};
		filter.DenyList.NumSeverities = ARRAY_SIZE(severities_to_mute);
		filter.DenyList.pSeverityList = severities_to_mute;
		filter.DenyList.NumIDs = ARRAY_SIZE(messages_to_mute);
		filter.DenyList.pIDList = messages_to_mute;

		res = info_queue->PushStorageFilter(&filter);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_check_capabilities() {
	// Check feature levels.
	const D3D_FEATURE_LEVEL FEATURE_LEVELS[] = {
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_12_0,
		D3D_FEATURE_LEVEL_12_1,
		D3D_FEATURE_LEVEL_12_2,
	};

	D3D12_FEATURE_DATA_FEATURE_LEVELS feat_levels = {};
	feat_levels.NumFeatureLevels = ARRAY_SIZE(FEATURE_LEVELS);
	feat_levels.pFeatureLevelsRequested = FEATURE_LEVELS;

	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &feat_levels, sizeof(feat_levels));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// Example: D3D_FEATURE_LEVEL_12_1 = 0xc100.
	uint32_t feat_level_major = feat_levels.MaxSupportedFeatureLevel >> 12;
	uint32_t feat_level_minor = (feat_levels.MaxSupportedFeatureLevel >> 16) & 0xff;
	feature_level = feat_level_major * 10 + feat_level_minor;

	// Fill device capabilities.
	device_capabilities.device_family = DEVICE_DIRECTX;
	device_capabilities.version_major = feature_level / 10;
	device_capabilities.version_minor = feature_level % 10;

	// Assume not supported until proven otherwise.
	multiview_capabilities.is_supported = false;
	multiview_capabilities.geometry_shader_is_supported = false;
	multiview_capabilities.tessellation_shader_is_supported = false;
	multiview_capabilities.max_view_count = 0;
	multiview_capabilities.max_instance_count = 0;
	multiview_capabilities.is_supported = false;
	subgroup_capabilities.size = 0;
	subgroup_capabilities.wave_ops_supported = false;
	shader_capabilities.shader_model = (D3D_SHADER_MODEL)0;
	shader_capabilities.native_16bit_ops = false;
	format_capabilities.relaxed_casting_supported = false;

	{
		static const D3D_SHADER_MODEL SMS_TO_CHECK[] = {
			// GodotNext: dxil_toolchain (#123). Probe up to 6.8.
			D3D_SHADER_MODEL_6_8,
			D3D_SHADER_MODEL_6_7,
			D3D_SHADER_MODEL_6_6,
			D3D_SHADER_MODEL_6_5,
			D3D_SHADER_MODEL_6_4,
			D3D_SHADER_MODEL_6_3,
			D3D_SHADER_MODEL_6_2,
			D3D_SHADER_MODEL_6_1,
			D3D_SHADER_MODEL_6_0, // Determined by NIR (dxil_min_shader_model).
		};

		D3D12_FEATURE_DATA_SHADER_MODEL shader_model = {};
		for (uint32_t i = 0; i < ARRAY_SIZE(SMS_TO_CHECK); i++) {
			shader_model.HighestShaderModel = SMS_TO_CHECK[i];
			res = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model));
			if (SUCCEEDED(res)) {
				shader_capabilities.shader_model = shader_model.HighestShaderModel;
				break;
			}
			if (res == E_INVALIDARG) {
				continue; // Must assume the device doesn't know about the SM just checked.
			}
			ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		}

#define D3D_SHADER_MODEL_TO_STRING(m_sm) vformat("%d.%d", (m_sm >> 4), (m_sm & 0xf))

		ERR_FAIL_COND_V_MSG(shader_capabilities.shader_model < SMS_TO_CHECK[ARRAY_SIZE(SMS_TO_CHECK) - 1], ERR_UNAVAILABLE,
				vformat("No support for any of the suitable shader models (%s-%s) has been found.", D3D_SHADER_MODEL_TO_STRING(SMS_TO_CHECK[ARRAY_SIZE(SMS_TO_CHECK) - 1]), D3D_SHADER_MODEL_TO_STRING(SMS_TO_CHECK[0])));

		print_verbose("- Shader:");
		print_verbose("  model: " + D3D_SHADER_MODEL_TO_STRING(shader_capabilities.shader_model));
		// GodotNext: dxil_toolchain (#123), dxil_atomics (#279), dxil_nonuniform (#293), dxil_mesh_shaders (#122).
		if (RenderingShaderContainerD3D12::is_raytracing_supported()) {
			PackedStringArray mesa_features;
			mesa_features.push_back("ray query and ray-tracing stages");
			if (RenderingShaderContainerD3D12::declares_atomics_without_readnone()) {
				mesa_features.push_back("atomics without readnone");
			}
			if (RenderingShaderContainerD3D12::marks_non_uniform_resource_indices()) {
				mesa_features.push_back("non-uniform resource indices");
			}
			if (RenderingShaderContainerD3D12::is_mesh_shading_supported()) {
				mesa_features.push_back("mesh and amplification shaders");
			}
			if (RenderingShaderContainerD3D12::is_int64_atomics_supported()) {
				mesa_features.push_back("64-bit integer atomics");
			}
			print_verbose(vformat("  Mesa NIR library: GodotNext %s, with %s", RenderingShaderContainerD3D12::get_mesa_label(), String(", ").join(mesa_features)));
		} else {
			print_verbose("  Mesa NIR library: upstream, without ray query");
		}
	}

	shader_container_format.set_lib_d3d12(context_driver->lib_d3d12);

	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	ERR_FAIL_COND_V_MSG(!options.TypedUAVLoadAdditionalFormats, ERR_UNAVAILABLE, "No support for Typed UAV Load Additional Formats has been found.");

	D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1));
	if (SUCCEEDED(res)) {
		subgroup_capabilities.size = options1.WaveLaneCountMin;
		subgroup_capabilities.wave_ops_supported = options1.WaveOps;
		int64_atomics_capabilities.int64_shader_ops = options1.Int64ShaderOps; // GodotNext: rd_atomics64 (#175).
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS2 options2 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options2, sizeof(options2));
	if (SUCCEEDED(res)) {
		misc_features_support.depth_bounds_supported = options2.DepthBoundsTestSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3));
	if (SUCCEEDED(res)) {
		// https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_view_instancing_tier
		// https://microsoft.github.io/DirectX-Specs/d3d/ViewInstancing.html#sv_viewid
		if (options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_1) {
			multiview_capabilities.is_supported = true;
			multiview_capabilities.geometry_shader_is_supported = options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_3;
			multiview_capabilities.tessellation_shader_is_supported = options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_3;
			multiview_capabilities.max_view_count = D3D12_MAX_VIEW_INSTANCE_COUNT;
			multiview_capabilities.max_instance_count = UINT32_MAX;
		}
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &options4, sizeof(options4));
	if (SUCCEEDED(res)) {
		shader_capabilities.native_16bit_ops = options4.Native16BitShaderOpsSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof(options6));
	if (SUCCEEDED(res)) {
		if (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_1) {
			fsr_capabilities.pipeline_supported = true;
			if (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2) {
				fsr_capabilities.primitive_supported = true;
				fsr_capabilities.attachment_supported = true;
				fsr_capabilities.min_texel_size = Size2i(options6.ShadingRateImageTileSize, options6.ShadingRateImageTileSize);
				fsr_capabilities.max_texel_size = Size2i(8, 8);
			}
		}
	}

	// GodotNext: rd_atomics64 (#175)
	D3D12_FEATURE_DATA_D3D12_OPTIONS9 options9 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options9, sizeof(options9));
	if (SUCCEEDED(res)) {
		int64_atomics_capabilities.typed_resource_supported = options9.AtomicInt64OnTypedResourceSupported;
		int64_atomics_capabilities.group_shared_supported = options9.AtomicInt64OnGroupSharedSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS11 options11 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11, &options11, sizeof(options11));
	if (SUCCEEDED(res)) {
		int64_atomics_capabilities.descriptor_heap_resource_supported = options11.AtomicInt64OnDescriptorHeapResourceSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
	if (SUCCEEDED(res)) {
		format_capabilities.relaxed_casting_supported = options12.RelaxedFormatCastingSupported;
		barrier_capabilities.enhanced_barriers_supported = options12.EnhancedBarriersSupported;
	}
	if (D3D12Hooks::has_library_override() && barrier_capabilities.enhanced_barriers_supported) {
		// GodotNext: pu_streamline_reflex (#209), pu_dlss_fg (#200). Interposer libraries
		// (e.g. Streamline) proxy command lists and swap-chain buffers using legacy D3D12
		// resource states, which cannot be mixed with Enhanced Barriers on the same command list.
		barrier_capabilities.enhanced_barriers_supported = false;
		print_verbose("D3D12: Using legacy resource barriers while a D3D12 library override is active.");
	}
#ifdef DEBUG_ENABLED
	// GodotNext: d3d12_dxr (#118), pu_dlss_d3d12 (#119). Debug builds can force the legacy
	// resource-state path, so both barrier paths can be validated on a device with enhanced barriers.
	const D3D12BarrierMode barrier_mode = d3d12_resolve_barrier_mode(
			barrier_capabilities.enhanced_barriers_supported,
			true,
			OS::get_singleton()->get_environment("GODOT_D3D12_FORCE_LEGACY_BARRIERS"),
			OS::get_singleton()->get_environment("GODOT_D3D12_LEGACY_BARRIERS"));
	barrier_capabilities.enhanced_barriers_supported = barrier_mode.enhanced_barriers;
	if (barrier_mode.forced_legacy && barrier_mode.log_line[0] != '\0') {
		print_line(barrier_mode.log_line);
	}
#endif

	D3D12_FEATURE_DATA_D3D12_OPTIONS19 options19 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &options19, sizeof(options19));
	if (SUCCEEDED(res)) {
		sampler_capabilities.aniso_filter_with_point_mip_supported = options19.AnisoFilterWithPointMipSupported;
		// GodotNext: rd_bindless (#176).
		if (options19.MaxViewDescriptorHeapSize > 0) {
			bindless_capabilities.max_view_descriptor_heap_size = options19.MaxViewDescriptorHeapSize;
		}
	}

	// GodotNext: rd_indirect_count (#177). SV_StartVertexLocation and SV_StartInstanceLocation (shader model 6.8).
	D3D12_FEATURE_DATA_D3D12_OPTIONS21 options21 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &options21, sizeof(options21));
	if (SUCCEEDED(res)) {
		shader_capabilities.extended_command_info_supported = options21.ExtendedCommandInfoSupported;
	}
	print_verbose(vformat("- D3D12 indirect draws: base instance in shaders %s (shader model %s, extended command information %s)", shader_capabilities.base_instance_native_supported() ? "supported" : "not supported", D3D_SHADER_MODEL_TO_STRING(shader_capabilities.shader_model), shader_capabilities.extended_command_info_supported ? "supported" : "not supported"));

	// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). Mesh shaders need mesh shader tier 1 and a Mesa NIR
	// library that translates task and mesh stages to DXIL (25.3.1-gn4 or later). One line logs the state and tier.
	D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7));
	if (SUCCEEDED(res)) {
		mesh_shader_tier = uint32_t(options7.MeshShaderTier);
	}
	String mesh_shader_line;
	mesh_shader_caps = d3d12_mesh_shader_caps(mesh_shader_tier, RenderingShaderContainerD3D12::is_mesh_shading_supported(), mesh_shader_line);
	print_line(mesh_shader_line);

	if (fsr_capabilities.pipeline_supported || fsr_capabilities.primitive_supported || fsr_capabilities.attachment_supported) {
		print_verbose("- D3D12 Variable Rate Shading supported:");
		if (fsr_capabilities.pipeline_supported) {
			print_verbose("  Draw call");
		}
		if (fsr_capabilities.primitive_supported) {
			print_verbose("  Primitive");
		}
		if (fsr_capabilities.attachment_supported) {
			print_verbose(String("  Screen-space image (tile size: ") + itos(fsr_capabilities.min_texel_size.x) + ")");
		}
	} else {
		print_verbose("- D3D12 Variable Rate Shading not supported");
	}

	if (multiview_capabilities.is_supported) {
		print_verbose("- D3D12 multiview supported:");
		print_verbose("  max view count: " + itos(multiview_capabilities.max_view_count));
		//print_verbose("  max instances: " + itos(multiview_capabilities.max_instance_count)); // Hardcoded; not very useful at the moment.
	} else {
		print_verbose("- D3D12 multiview not supported");
	}

	if (format_capabilities.relaxed_casting_supported) {
#if 0
		print_verbose("- Relaxed casting supported");
#else
		// Certain configurations (Windows 11 with an updated NVIDIA driver) crash when using relaxed casting.
		// Therefore, we disable it temporarily until we can assure that it's reliable.
		// There are fallbacks in place that work in every case, if less efficient.
		format_capabilities.relaxed_casting_supported = false;
		print_verbose("- Relaxed casting supported (but disabled for now)");
#endif
	} else {
		print_verbose("- Relaxed casting not supported");
	}

	print_verbose(String("- D3D12 16-bit ops supported: ") + (shader_capabilities.native_16bit_ops ? "yes" : "no"));
	// GodotNext: rd_atomics64 (#175)
	print_verbose(vformat("- D3D12 64-bit atomics (DXIL toolchain %s): int64 shader ops %s, typed resources %s, group shared %s, descriptor heap resources %s",
			RenderingShaderContainerD3D12::is_int64_atomics_supported() ? "enabled" : "unavailable",
			int64_atomics_capabilities.int64_shader_ops ? "yes" : "no",
			int64_atomics_capabilities.typed_resource_supported ? "yes" : "no",
			int64_atomics_capabilities.group_shared_supported ? "yes" : "no",
			int64_atomics_capabilities.descriptor_heap_resource_supported ? "yes" : "no"));

	if (misc_features_support.depth_bounds_supported) {
		print_verbose("- Depth bounds test supported");
	} else {
		print_verbose("- Depth bounds test not supported");
	}

	// GodotNext: d3d12_dxr (#118). DXR 1.1 ray query: RaytracingTier 1.1, shader model 6.5 (6.6 for the
	// buffer device addresses the acceleration-structure path uses), ID3D12Device5, and a Mesa NIR library
	// that compiles ray query. The adapter's PCI IDs and its UMA flag decide the hardware flag (the RT-core
	// check, #283: an AMD UMA adapter is an integrated GPU and does not count).
	{
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
		res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
		raytracing_tier = SUCCEEDED(res) ? (uint32_t)options5.RaytracingTier : 0;
		if (raytracing_tier >= D3D12_RAYTRACING_TIER_1_0) {
			device->QueryInterface(device_5.GetAddressOf());
		}
		const uint32_t effective_tier = device_5 ? raytracing_tier : 0;

		DXGI_ADAPTER_DESC adapter_desc = {};
		if (SUCCEEDED(adapter->GetDesc(&adapter_desc))) {
			adapter_vendor_id = adapter_desc.VendorId;
			adapter_device_id = adapter_desc.DeviceId;
		}
		LARGE_INTEGER umd_version = {};
		if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_version))) {
			adapter_driver_version = (uint64_t)umd_version.QuadPart;
		}

		D3D12_FEATURE_DATA_ARCHITECTURE1 architecture = {}; // NodeIndex 0: the adapter itself.
		const bool uma = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &architecture, sizeof(architecture))) && architecture.UMA;

		ray_query_caps = d3d12_ray_query_caps(effective_tier, (uint32_t)shader_capabilities.shader_model, RenderingShaderContainerD3D12::is_raytracing_supported(), adapter_vendor_id, adapter_device_id, uma);
		// GodotNext: d3d12_rt_pipelines (#121)
		if (ray_query_caps.ray_query) {
			device->QueryInterface(device_7.GetAddressOf());
		}
		raytracing_pipeline_caps = d3d12_raytracing_pipeline_caps(ray_query_caps.ray_query, device_7 != nullptr);
		acceleration_structure_limits = AccelerationStructureLimits();
		if (ray_query_caps.ray_query) {
			acceleration_structure_limits.max_instances = D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE;
			acceleration_structure_limits.max_geometries = D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE;
			acceleration_structure_limits.max_primitives = D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE;
			// An AS is an SRV; tier 1 and 2 shader-visible heaps hold up to 1,000,000 descriptors.
			acceleration_structure_limits.max_per_stage = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
			acceleration_structure_limits.min_scratch_offset_alignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
		}
		const String tier_name = raytracing_tier == 0 ? String("none") : vformat("%d.%d", raytracing_tier / 10, raytracing_tier % 10);
		print_verbose("- D3D12 driver version key: " + get_driver_version_key());
		if (ray_query_caps.ray_query) {
			print_verbose(vformat("- D3D12 ray query (DXR 1.1) supported, hardware %s (%s; raytracing tier %s, vendor 0x%04X device 0x%04X, UMA %s)", ray_query_caps.hardware ? "yes" : "no", ray_query_caps.hardware_note, tier_name, adapter_vendor_id, adapter_device_id, uma ? "yes" : "no"));
			// GodotNext: d3d12_rt_pipelines (#121)
			print_verbose(vformat("- D3D12 RT pipelines: %s, pipeline libraries: %s, indirect trace: %s", raytracing_pipeline_caps.pipeline ? "yes" : "no", raytracing_pipeline_caps.library ? "yes" : "no (no ID3D12Device7)", raytracing_pipeline_caps.trace_rays_indirect ? "yes" : "no"));
		} else {
			print_verbose(vformat("- D3D12 ray query (DXR 1.1) not supported: needs %s (raytracing tier %s, shader model %s)", ray_query_caps.missing, tier_name, D3D_SHADER_MODEL_TO_STRING(shader_capabilities.shader_model)));
		}
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_get_device_limits() {
	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// https://docs.microsoft.com/en-us/windows/win32/direct3d12/hardware-support
	device_limits.max_srvs_per_shader_stage = options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1 ? 128 : UINT64_MAX;
	device_limits.max_cbvs_per_shader_stage = options.ResourceBindingTier <= D3D12_RESOURCE_BINDING_TIER_2 ? 14 : UINT64_MAX;
	device_limits.max_samplers_across_all_stages = options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1 ? 16 : 2048;
	// GodotNext: rd_bindless (#176). A 65,536-descriptor SRV range needs resource binding tier 2: tier 1
	// allows 128 SRVs per shader stage. Any vendor: table reads at non-uniform indices rely on the hardware,
	// because the DXIL does not mark them (see BindlessCapabilities).
	if (options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2 || !barrier_capabilities.enhanced_barriers_supported) {
		print_verbose("D3D12: Bindless tables are not supported: they need resource binding tier 2 and enhanced barriers.");
	} else {
		bindless_capabilities.supported = true;
	}
	if (options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1) {
		device_limits.max_uavs_across_all_stages = feature_level <= 110 ? 8 : 64;
	} else if (options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_2) {
		device_limits.max_uavs_across_all_stages = 64;
	} else {
		device_limits.max_uavs_across_all_stages = UINT64_MAX;
	}

	// Retrieving the timestamp frequency requires creating a command queue that will be discarded immediately.
	ComPtr<ID3D12CommandQueue> unused_command_queue;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	res = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(unused_command_queue.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

	res = unused_command_queue->GetTimestampFrequency(&device_limits.timestamp_frequency);
	if (!SUCCEEDED(res)) {
		print_verbose("D3D12: GetTimestampFrequency failed with error " + vformat("0x%08ux", (uint64_t)res) + ". Timestamps will be inaccurate.");
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_initialize_allocator() {
	D3D12MA::ALLOCATOR_DESC allocator_desc = {};
	allocator_desc.pDevice = device.Get();
	allocator_desc.pAdapter = adapter.Get();
	allocator_desc.Flags = D3D12MA_RECOMMENDED_ALLOCATOR_FLAGS | D3D12MA::ALLOCATOR_FLAG_DONT_PREFER_SMALL_BUFFERS_COMMITTED;

	HRESULT res = D3D12MA::CreateAllocator(&allocator_desc, &allocator);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::CreateAllocator failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	if (allocator->IsGPUUploadHeapSupported()) {
		dynamic_persistent_upload_heap = D3D12_HEAP_TYPE_GPU_UPLOAD;
		print_verbose("D3D12: Device supports GPU UPLOAD heap.");
	} else {
		dynamic_persistent_upload_heap = D3D12_HEAP_TYPE_UPLOAD;
		// Print it as a warning (instead of verbose) because in the rare chance this lesser-used code path
		// causes bugs, we get an inkling of what's going on (i.e. in order to repro bugs locally).
		print_verbose("D3D12: Device does NOT support GPU UPLOAD heap. ReBAR must be enabled for this feature. Regular UPLOAD heaps will be used as fallback.");
	}

	misc_features_support.uma_supported = allocator->IsUMA();
	misc_features_support.gpu_upload_heap_supported = allocator->IsGPUUploadHeapSupported();
	// GodotNext: d3d12_dxr (#118). The allocator is created without ALLOCATOR_FLAG_DONT_USE_TIGHT_ALIGNMENT,
	// so it uses tight alignment whenever the device supports it. Acceleration structures and their build
	// scratch then get 256 bytes of padding to start on a 256-byte boundary.
	misc_features_support.tight_alignment_supported = allocator->IsTightAlignmentSupported();
	print_verbose(vformat("D3D12: Tight placed-resource alignment %s.", misc_features_support.tight_alignment_supported ? "supported (D3D12_TIGHT_ALIGNMENT_TIER_1)" : "not supported"));

	// If UMA is supported but GPU upload heap isn't, the same functionality can be achieved
	// by creating resources from a pool with the same properties as an upload heap.
	//
	// We also create this pool to support buffer device addresses for UPLOAD heaps.
	// The limitation preventing UPLOAD heaps from being used for unordered access is a
	// runtime validation that GPUs normally support with the same heap properties.
	if (shader_capabilities.buffer_device_address_supported() || (misc_features_support.uma_supported && !misc_features_support.gpu_upload_heap_supported)) {
		D3D12MA::POOL_DESC pool_desc = {};
#if defined(_MSC_VER) || !defined(_WIN32)
		pool_desc.HeapProperties = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
#else
		device->GetCustomHeapProperties(&pool_desc.HeapProperties, 0, D3D12_HEAP_TYPE_UPLOAD);
#endif
		pool_desc.HeapFlags = D3D12MA_RECOMMENDED_HEAP_FLAGS | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		res = allocator->CreatePool(&pool_desc, custom_upload_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Also create a pool for READBACK heaps.
	if (shader_capabilities.buffer_device_address_supported()) {
		D3D12MA::POOL_DESC pool_desc = {};
#if defined(_MSC_VER) || !defined(_WIN32)
		pool_desc.HeapProperties = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_READBACK);
#else
		device->GetCustomHeapProperties(&pool_desc.HeapProperties, 0, D3D12_HEAP_TYPE_READBACK);
#endif
		pool_desc.HeapFlags = D3D12MA_RECOMMENDED_HEAP_FLAGS | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		res = allocator->CreatePool(&pool_desc, custom_readback_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	return OK;
}

static Error create_command_signature(ID3D12Device *device, D3D12_INDIRECT_ARGUMENT_TYPE p_type, uint32_t p_stride, ComPtr<ID3D12CommandSignature> *r_cmd_sig) {
	D3D12_INDIRECT_ARGUMENT_DESC iarg_desc = {};
	iarg_desc.Type = p_type;
	D3D12_COMMAND_SIGNATURE_DESC cs_desc = {};
	cs_desc.ByteStride = p_stride;
	cs_desc.NumArgumentDescs = 1;
	cs_desc.pArgumentDescs = &iarg_desc;
	cs_desc.NodeMask = 0;
	HRESULT res = device->CreateCommandSignature(&cs_desc, nullptr, IID_PPV_ARGS(r_cmd_sig->GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "CreateCommandSignature failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return OK;
}

Error RenderingDeviceDriverD3D12::_initialize_frames(uint32_t p_frame_count) {
	uint32_t num_resource_descriptors = GLOBAL_GET("rendering/rendering_device/d3d12/max_resource_descriptors");
	uint32_t num_sampler_descriptors = GLOBAL_GET("rendering/rendering_device/d3d12/max_sampler_descriptors");

	// GodotNext: rd_bindless (#176). Room for bindless tables in the shader-visible heaps, beside what the
	// project settings ask for. Both reservations or neither: a shader-visible CBV/SRV/UAV heap holds at most
	// max_view_descriptor_heap_size descriptors and a sampler heap at most 2,048 samplers, and when either
	// reservation does not fit, nothing is reserved and the device does not report SUPPORTS_BINDLESS.
	if (bindless_capabilities.supported) {
		const bool resources_fit = uint64_t(num_resource_descriptors) + BindlessCapabilities::RESOURCE_DESCRIPTORS <= uint64_t(bindless_capabilities.max_view_descriptor_heap_size);
		const bool samplers_fit = uint64_t(num_sampler_descriptors) + BindlessCapabilities::SAMPLER_DESCRIPTORS <= uint64_t(D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
		if (resources_fit && samplers_fit) {
			bindless_capabilities.resource_descriptors = BindlessCapabilities::RESOURCE_DESCRIPTORS;
			bindless_capabilities.sampler_descriptors = BindlessCapabilities::SAMPLER_DESCRIPTORS;
			num_resource_descriptors += bindless_capabilities.resource_descriptors;
			num_sampler_descriptors += bindless_capabilities.sampler_descriptors;
		} else {
			bindless_capabilities.supported = false;
		}
		print_verbose(vformat("D3D12: Bindless tables: %d resource and %d sampler descriptors reserved (heaps of at most %d and %d descriptors).", bindless_capabilities.resource_descriptors, bindless_capabilities.sampler_descriptors, bindless_capabilities.max_view_descriptor_heap_size, D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE));
	}

	Error err = resource_descriptor_heap.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, num_resource_descriptors, true);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = sampler_descriptor_heap.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, num_sampler_descriptors, true);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	// GodotNext: rd_bindless (#176). Taken before anything else allocates from the heaps.
	if (bindless_capabilities.supported) {
		err = bindless_resource_reservation.initialize(resource_descriptor_heap, bindless_capabilities.resource_descriptors, RenderingShaderContainerD3D12::BINDLESS_RESOURCE_RANGE_SIZE);
		ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);
		err = bindless_sampler_reservation.initialize(sampler_descriptor_heap, bindless_capabilities.sampler_descriptors, RenderingShaderContainerD3D12::BINDLESS_SAMPLER_RANGE_SIZE);
		ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);
	}

	resource_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	rtv_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	dsv_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

	err = rtv_descriptor_heap_pool.allocate(1, device.Get(), null_rtv_alloc);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	D3D12_RENDER_TARGET_VIEW_DESC rtv_desc_null = {};
	rtv_desc_null.Format = DXGI_FORMAT_R8_UINT;
	rtv_desc_null.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	device->CreateRenderTargetView(nullptr, &rtv_desc_null, null_rtv_alloc.cpu_handle);

	frames.resize(p_frame_count);

	return OK;
}

// GodotNext: rd_indirect_count (#177)
static uint32_t indirect_argument_size(D3D12_INDIRECT_ARGUMENT_TYPE p_type) {
	switch (p_type) {
		case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
			return sizeof(D3D12_DRAW_ARGUMENTS);
		case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
			return sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
		case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
			return sizeof(D3D12_DISPATCH_ARGUMENTS);
		// GodotNext: rd_mesh_shaders (#178). Made on first use only: a device without mesh shaders cannot create it.
		case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
			return sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
		// GodotNext: d3d12_rt_pipelines (#121)
		case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
			return sizeof(D3D12_DISPATCH_RAYS_DESC);
		default:
			return 0;
	}
}

ID3D12CommandSignature *RenderingDeviceDriverD3D12::_get_indirect_cmd_signature(D3D12_INDIRECT_ARGUMENT_TYPE p_type, uint32_t p_stride, uint32_t p_max_count) {
	const uint32_t argument_size = indirect_argument_size(p_type);
	const uint32_t stride = D3D12CommandSignatureCache<IndirectCommandSignature>::get_stride(p_stride, argument_size, p_max_count);
	ERR_FAIL_COND_V_MSG(stride < argument_size || (stride % 4) != 0, nullptr, vformat("An indirect stride of %d bytes is not a multiple of 4 of at least %d bytes.", stride, argument_size));
	ID3D12Device *d3d_device = device.Get();
	bool valid = false;
	const IndirectCommandSignature signature = indirect_cmd_signatures.get(
			uint32_t(p_type), stride, [d3d_device](uint32_t p_signature_type, uint32_t p_signature_stride, IndirectCommandSignature &r_signature) {
				return create_command_signature(d3d_device, D3D12_INDIRECT_ARGUMENT_TYPE(p_signature_type), p_signature_stride, &r_signature.signature) == OK;
			},
			valid);
	ERR_FAIL_COND_V(!valid, nullptr);
	// The cache keeps a reference, so the pointer outlives this copy.
	return signature.signature.Get();
}

Error RenderingDeviceDriverD3D12::_initialize_command_signatures() {
	// GodotNext: rd_indirect_count (#177). The tightly packed signatures; other strides are made on first use.
	const D3D12_INDIRECT_ARGUMENT_TYPE types[] = { D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH };
	for (const D3D12_INDIRECT_ARGUMENT_TYPE type : types) {
		ERR_FAIL_NULL_V(_get_indirect_cmd_signature(type, 0, 1), ERR_CANT_CREATE);
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	glsl_type_singleton_init_or_ref();

	context_device = context_driver->device_get(p_device_index);
	adapter.Attach(context_driver->create_adapter(p_device_index));
	ERR_FAIL_NULL_V(adapter, ERR_CANT_CREATE);

	DXGI_ADAPTER_DESC adapter_desc;
	HRESULT res = adapter->GetDesc(&adapter_desc);
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

	// Set the pipeline cache ID based on the adapter information.
	pipeline_cache_id = String::hex_encode_buffer((uint8_t *)&adapter_desc.AdapterLuid, sizeof(LUID));
	pipeline_cache_id += "-driver-" + itos(adapter_desc.Revision);

	Error err = _initialize_device();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _check_capabilities();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _get_device_limits();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_allocator();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_frames(p_frame_count);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_command_signatures();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	return OK;
}
