#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAMECAPTURE_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAMECAPTURE_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <memory>
#include <thread>

namespace Libs::Graphics {

struct GraphicContext;
struct VulkanImage;
class CommandScheduler;

// Pictures of the presented game frame for tools, independent of the window system.
// KYTY_FRAME_CAPTURE_SOCKET=<path>: a Unix socket taking one request per line, `<id> <png path>`.
// Each request takes the next presented frame no earlier request took (requests sent together picture
// consecutive presents); it is copied to host memory in its present command buffer; a writer
// thread waits for that submission's tick, encodes the PNG and answers `<id> done frame=<n> <w>x<h>` or
// `<id> error <reason>`. Linux only; without the variable nothing runs.
class FrameCapture final {
public:
	FrameCapture(GraphicContext& graphics, CommandScheduler& scheduler);
	~FrameCapture();
	FrameCapture(const FrameCapture&)            = delete;
	FrameCapture& operator=(const FrameCapture&) = delete;

	// A request waits for the next presented frame.
	[[nodiscard]] bool Pending() const noexcept;
	// Records the copy of `frame` (in eTransferSrcOptimal) into the present command buffer.
	// `frame_number` counts presented frames.
	void Record(vk::CommandBuffer command, const VulkanImage& frame, uint64_t frame_number);
	// The present command holding the copy was submitted as `tick`.
	void Submitted(uint64_t tick);

private:
	struct Shared;
	struct Readback;

	void Listen();
	void Write();

	GraphicContext&         m_graphics;
	CommandScheduler&       m_scheduler;
	std::shared_ptr<Shared> m_shared;
	std::unique_ptr<Readback> m_recorded;
	std::thread             m_listen_thread;
	std::thread             m_write_thread;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAMECAPTURE_H_
