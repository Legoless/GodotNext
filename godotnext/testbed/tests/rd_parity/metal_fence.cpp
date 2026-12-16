/**************************************************************************/
/*  metal_fence.cpp                                                       */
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

// Build from the repository root on macOS with clang++ -std=c++17 -fblocks -I. -Ithirdparty/metal-cpp
// -framework Foundation -framework Metal godotnext/testbed/tests/rd_parity/metal_fence.cpp -o local/metal_fence.
// The host delays only a private queue. No busy loop or slow GPU workload is required.
#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#include "drivers/metal/metal_command_fence.h"

#include <chrono>
#include <cstdio>
#include <thread>

static bool check_fence() {
	NS::SharedPtr<MTL::Device> device = NS::TransferPtr(MTL::CreateSystemDefaultDevice());
	if (!device) {
		return false;
	}
	NS::SharedPtr<MTL::CommandQueue> queue = NS::TransferPtr(device->newCommandQueue());
	NS::SharedPtr<MTL::SharedEvent> gate = NS::TransferPtr(device->newSharedEvent());
	if (!queue || !gate) {
		return false;
	}
	MTL3::CommandFence fence;
	if (fence.wait()) {
		return false;
	}
	for (uint64_t serial = 1; serial <= 2; serial++) {
		MTL::CommandBuffer *commands = queue->commandBuffer();
		if (commands == nullptr) {
			return false;
		}
		commands->encodeWait(gate.get(), serial);
		fence.signal(commands);
		commands->commit();
		std::thread release([serial, gate]() {
			// The first wait crosses the old two-second timeout. The second
			// verifies that a reused fence follows its new submission.
			std::this_thread::sleep_for(std::chrono::milliseconds(serial == 1 ? 2200 : 20));
			gate->setSignaledValue(serial);
		});
		NS::SharedPtr<MTL::CommandBuffer> finished = fence.wait();
		const bool complete = finished.get() == commands && finished->status() == MTL::CommandBufferStatusCompleted && gate->signaledValue() == serial;
		release.join();
		if (!complete || fence.wait()) {
			return false;
		}
	}
	return true;
}

int main() {
	NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
	const bool passed = check_fence();
	pool->release();
	std::printf("GODOTNEXT_RESULT {\"pass\":%s}\n", passed ? "true" : "false");
	return passed ? 0 : 1;
}
