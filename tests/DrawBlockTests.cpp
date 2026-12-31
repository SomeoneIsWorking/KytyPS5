// Draws built into one block (renderer/drawBlock) give the chip the same as the draws recorded one
// by one, and the comparison that proves it finds each fault a player would see: a wrong model
// place, texture, material state or constant, and a lost or repeated draw. No Vulkan device.

#include "graphics/host_gpu/renderer/drawBlock/blockEncoder.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <vector>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace {

using namespace Libs::Graphics;
using namespace Libs::Graphics::DrawBlock;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (!condition) {
		std::printf("FAILED: %s\n", what);
		++g_failures;
	}
}

template <typename Handle>
Handle MakeHandle(uint64_t value) {
	typename Handle::CType raw {};
	static_assert(sizeof(raw) == sizeof(value));
	std::memcpy(&raw, &value, sizeof(raw));
	return Handle(raw);
}

// A draw that owns what ResolvedDraw points to.
struct TestDraw {
	uint64_t                                pipeline = 1;
	uint64_t                                layout   = 1;
	StateValues                             state;
	std::vector<VertexBufferValue>          vertices;
	IndexBufferValue                        indices;
	std::vector<vk::DescriptorBufferInfo>   buffers;
	std::vector<vk::DescriptorImageInfo>    images;
	std::vector<uint8_t>                    push;
	std::vector<vk::DrawIndexedIndirectCommand> commands;
	std::vector<vk::WriteDescriptorSet>     writes;
	bool                                    without_images = false;

	ResolvedDraw Resolved() {
		writes.clear();
		vk::WriteDescriptorSet write {};
		write.dstBinding      = 0;
		write.descriptorType  = vk::DescriptorType::eStorageBuffer;
		write.descriptorCount = static_cast<uint32_t>(buffers.size());
		write.pBufferInfo     = buffers.data();
		writes.push_back(write);
		if (!without_images) {
			write.dstBinding      = 5;
			write.descriptorType  = vk::DescriptorType::eSampledImage;
			write.descriptorCount = static_cast<uint32_t>(images.size());
			write.pBufferInfo     = nullptr;
			write.pImageInfo      = images.data();
			writes.push_back(write);
		}
		return {.pipeline       = MakeHandle<vk::Pipeline>(pipeline),
		        .layout         = MakeHandle<vk::PipelineLayout>(layout),
		        .push_stages    = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
		        .state          = state,
		        .vertex_buffers = vertices,
		        .index_buffer   = indices,
		        .writes         = writes,
		        .push           = push,
		        .indexed        = true,
		        .draws          = commands};
	}
};

StateValues MakeState(uint32_t kind) {
	StateValues        state;
	const vk::Viewport viewport {0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f};
	const vk::Rect2D   scissor {{0, 0}, {1920, 1080 - kind / 4u}};
	const float        blend[4] {};
	const vk::Bool32   writes[2] {VK_TRUE, VK_TRUE};
	state.setViewportWithCount(1, &viewport);
	state.setScissorWithCount(1, &scissor);
	state.setLineWidth(1.0f);
	state.setBlendConstants(blend);
	state.setDepthTestEnable(VK_TRUE);
	state.setDepthWriteEnable(VK_TRUE);
	state.setDepthCompareOp(vk::CompareOp::eLessOrEqual);
	state.setDepthBiasEnable(kind % 2u);
	if (kind % 2u != 0) {
		state.setDepthBias(1.0f, 0.0f, 2.0f);
	}
	state.setStencilTestEnable(kind % 3u == 0 ? VK_TRUE : VK_FALSE);
	if (kind % 3u == 0) {
		const auto both = vk::StencilFaceFlagBits::eFrontAndBack;
		state.setStencilOp(both, vk::StencilOp::eKeep, vk::StencilOp::eReplace,
		                   vk::StencilOp::eKeep, vk::CompareOp::eAlways);
		state.setStencilCompareMask(both, 0xff);
		state.setStencilWriteMask(both, 0xff);
		state.setStencilReference(both, kind);
	}
	state.setCullMode(kind % 2u != 0 ? vk::CullModeFlagBits::eBack : vk::CullModeFlagBits::eNone);
	state.setFrontFace(vk::FrontFace::eClockwise);
	state.setDepthBoundsTestEnable(VK_FALSE);
	state.setColorWriteEnableEXT(2, writes);
	return state;
}

// Buffers 100 and 101 are the caches of guest memory from 0x10000 and 0x90000, 200 and 201 rings
// that hold copies.
struct TestPlaces: PlaceFinder {
	std::vector<uint8_t> guest = std::vector<uint8_t>(0x100000);
	std::vector<uint8_t> ring  = std::vector<uint8_t>(0x10000);
	std::vector<uint8_t> other = std::vector<uint8_t>(0x10000);

	TestPlaces() {
		std::mt19937 random {7};
		for (auto& byte: guest) {
			byte = static_cast<uint8_t>(random());
		}
	}
	[[nodiscard]] Place Find(vk::Buffer buffer, uint64_t offset, uint64_t) const override {
		if (buffer == MakeHandle<vk::Buffer>(100) || buffer == MakeHandle<vk::Buffer>(101)) {
			const auto address = (buffer == MakeHandle<vk::Buffer>(100) ? 0x10000u : 0x90000u) + offset;
			return {address, guest.data() + address};
		}
		return {0, (buffer == MakeHandle<vk::Buffer>(200) ? ring : other).data() + offset};
	}
};

std::vector<TestDraw> MakeDraws(uint32_t count) {
	std::mt19937          random {11};
	std::vector<TestDraw> draws;
	const auto            pick = [&](uint32_t n) { return static_cast<uint32_t>(random() % n); };
	for (uint32_t i = 0; i < count; i++) {
		// Often only the constants differ from the draw before, as in the game.
		TestDraw draw = i != 0 && pick(3) != 0 ? draws.back() : TestDraw {};
		if (draw.buffers.empty()) {
			draw.pipeline = 1 + pick(4);
			draw.layout   = 1 + draw.pipeline / 3u;
			draw.state    = MakeState(pick(6));
			draw.images.resize(4);
			const auto set = pick(5);
			for (uint32_t n = 0; n < 4; n++) {
				draw.images[n] = {MakeHandle<vk::Sampler>(1 + n), MakeHandle<vk::ImageView>(1 + set * 4u + n),
				                  vk::ImageLayout::eShaderReadOnlyOptimal};
			}
			draw.buffers.resize(3, {MakeHandle<vk::Buffer>(100), 0, 64});
		}
		draw.buffers[1].offset = 256u * i;
		draw.vertices          = {{MakeHandle<vk::Buffer>(101), 4096u * pick(8), 1024},
		                          {MakeHandle<vk::Buffer>(101), 4096u * pick(2), 512}};
		draw.indices           = {MakeHandle<vk::Buffer>(100), 0x8000u + 64u * pick(4), vk::IndexType::eUint16};
		draw.push.assign(128, static_cast<uint8_t>(pick(3)));
		draw.commands.assign(pick(5) == 0 ? 3 : 1, vk::DrawIndexedIndirectCommand {36 + i, 1, 0, 0, 0});
		draws.push_back(std::move(draw));
	}
	return draws;
}

std::vector<DrawValues> ReadBack(const std::function<void(CommandStream::Encoder&)>& record) {
	auto                    ring = std::make_unique<CommandStream::Ring>(4u << 20u);
	CommandStream::Encoder  encoder(*ring, {});
	encoder.Begin(MakeHandle<vk::CommandBuffer>(1), 1, 0);
	record(encoder);
	ring->Publish();
	std::vector<DrawValues> values;
	ValueReader             reader(
	    [](void* context, const DrawValues& draw) {
		    static_cast<std::vector<DrawValues>*>(context)->push_back(draw);
	    },
	    &values);
	while (const auto* packet = ring->Peek()) {
		reader.Read(*packet);
		ring->Advance(packet->size);
	}
	return values;
}

std::vector<DrawValues> OneByOne(std::vector<TestDraw> draws) {
	return ReadBack([&](CommandStream::Encoder& encoder) {
		for (auto& draw: draws) {
			Block alone;
			alone.Add(draw.Resolved());
			alone.Encode(encoder);
		}
	});
}

std::vector<DrawValues> AsBlock(std::vector<TestDraw> draws, Block& block, EncodeCounts& counts) {
	for (auto& draw: draws) {
		block.Add(draw.Resolved());
	}
	return ReadBack([&](CommandStream::Encoder& encoder) { counts = block.Encode(encoder); });
}

struct Found {
	size_t     draws = 0; // that differ
	size_t     first = 0;
	Comparison comparison;
};
Found FindDifferences(const std::vector<DrawValues>& recorded, const std::vector<DrawValues>& block,
                      const PlaceFinder& places) {
	Found found;
	for (size_t i = 0; i < std::min(recorded.size(), block.size()); i++) {
		const auto comparison = Compare(recorded[i], block[i], places);
		if (comparison.difference != Difference::None && found.draws++ == 0) {
			found.first      = i;
			found.comparison = comparison;
		}
	}
	return found;
}

void TestBlockEqualsDraws() {
	const TestPlaces places;
	const auto       draws    = MakeDraws(300);
	const auto       recorded = OneByOne(draws);
	Block            block;
	EncodeCounts     counts;
	const auto       built = AsBlock(draws, block, counts);
	Check(recorded.size() == draws.size() && built.size() == draws.size(), "block: no draw is lost");
	const auto found = FindDifferences(recorded, built, places);
	Check(found.draws == 0, "block: every draw gives the chip the same");
	if (found.draws != 0) {
		std::printf("  draw %zu: %s %u\n", found.first, DifferenceName(found.comparison.difference),
		            found.comparison.detail);
	}
	Check(block.States() <= 6 && block.TextureSets() <= 5,
	      "block: a state or texture set shared by many draws is kept once");
	Check(counts.texture_sets < draws.size() / 2 && counts.pipelines < draws.size() / 2 &&
	          counts.state_parts < 19 * draws.size() / 4,
	      "block: what the draw before left in effect is not recorded again");
}

// One draw of the block is given a fault; the comparison must name it, at that draw. Draws after it
// may differ too: they rely on what it left in effect.
void TestPlantedFaults() {
	TestPlaces       places;
	constexpr size_t Bad   = 120;
	const auto       draws = MakeDraws(200);
	const auto       fault = [&](const char* name, Difference expected,
	                       const std::function<void(TestDraw&)>& plant) {
		auto bad = draws;
		plant(bad[Bad]);
		Block        block;
		EncodeCounts counts;
		const auto   found =
		    FindDifferences(OneByOne(draws), AsBlock(std::move(bad), block, counts), places);
		const bool named = found.draws == 1 && found.first == Bad &&
		                   found.comparison.difference == expected;
		if (!named) {
			std::printf("FAILED: planted fault: %s (found %zu, first at %zu: %s)\n", name, found.draws,
			            found.first, DifferenceName(found.comparison.difference));
			++g_failures;
		}
	};
	fault("another shader", Difference::Pipeline, [](TestDraw& d) { d.pipeline += 10; });
	fault("model four bytes off", Difference::VertexBuffer,
	      [](TestDraw& d) { d.vertices[0].offset += 4; });
	fault("other indices", Difference::IndexBuffer, [](TestDraw& d) { d.indices.offset += 2; });
	fault("constants of another object", Difference::Descriptor,
	      [](TestDraw& d) { d.buffers[1].offset += 256; });
	fault("shorter constants", Difference::Descriptor, [](TestDraw& d) { d.buffers[1].range -= 16; });
	fault("another texture", Difference::Descriptor,
	      [](TestDraw& d) { d.images[2].imageView = MakeHandle<vk::ImageView>(999); });
	fault("a texture in another layout", Difference::Descriptor,
	      [](TestDraw& d) { d.images[0].imageLayout = vk::ImageLayout::eGeneral; });
	fault("textures left out", Difference::MissingBinding, [](TestDraw& d) {
		d.without_images = true;
		d.layout += 10;
	});
	fault("push constant", Difference::PushConstants, [](TestDraw& d) { d.push[60] ^= 1; });
	fault("one index less", Difference::Draws, [](TestDraw& d) { d.commands[0].indexCount--; });
	fault("depth test off", Difference::State,
	      [](TestDraw& d) { d.state.setDepthTestEnable(VK_FALSE); });
	fault("a state never set", Difference::State, [](TestDraw& d) {
		d.state = {};
		d.state.setDepthTestEnable(VK_TRUE);
	});

	auto lost = draws;
	lost.erase(lost.begin() + Bad);
	Block        block;
	EncodeCounts counts;
	const auto   built = AsBlock(lost, block, counts);
	Check(built.size() + 1 == draws.size() &&
	          FindDifferences(OneByOne(draws), built, places).first == Bad,
	      "planted fault: a lost draw shows where it is missing");
}

// Constants may be bound from the cache by one side and copied by the other.
void TestCopiedConstants() {
	TestPlaces places;
	auto       draws    = MakeDraws(1);
	const auto recorded = OneByOne(draws);
	const auto guest    = 0x10000u + draws[0].buffers[1].offset;
	std::memcpy(places.ring.data() + 512, places.guest.data() + guest, 64);
	draws[0].buffers[1] = {MakeHandle<vk::Buffer>(200), 512, 64};
	Block        block;
	EncodeCounts counts;
	const auto   built = AsBlock(draws, block, counts);
	Check(Compare(recorded[0], built[0], places).difference == Difference::None,
	      "constants: a copy of the same bytes is the same");
	places.ring[512 + 63] ^= 1;
	Check(Compare(recorded[0], built[0], places).difference == Difference::Contents,
	      "constants: one byte written after the copy is found");
}

// What was recorded before the stream's begin is not known.
void TestIncomplete() {
	bool        complete = true;
	ValueReader reader([](void* context, const DrawValues& d) { *static_cast<bool*>(context) = d.complete; },
	                   &complete);
	reader.draw(3, 1, 0, 0);
	Check(!complete, "reader: a draw before the first begin is not compared");
	reader.Begin({});
	reader.draw(3, 1, 0, 0);
	Check(complete, "reader: a draw after a begin is");
	reader.Lost();
	reader.draw(3, 1, 0, 0);
	Check(!complete, "reader: nor one after commands went past the stream");
}

} // namespace

int main() {
	TestBlockEqualsDraws();
	TestPlantedFaults();
	TestCopiedConstants();
	TestIncomplete();
	if (g_failures != 0) {
		std::printf("DrawBlockTests: %d failure(s)\n", g_failures);
		return 1;
	}
	std::puts("DrawBlockTests: all cases passed");
	return 0;
}
