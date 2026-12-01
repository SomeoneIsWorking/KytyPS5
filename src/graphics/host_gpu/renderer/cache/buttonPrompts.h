#pragma once

#include <cstdint>

// AstroHybrid: keyboard button prompts. The launcher writes, for each of the game's button textures,
// its original bytes and a version with the bound keys drawn in (ASTROHYBRID_PROMPTS=<file>). Uploads
// of those textures are recognised by their guest bytes; the device used last picks which version the
// guest memory holds (ASTROHYBRID_PROMPTS_MODE=keyboard keeps the keys, auto follows the input).
namespace Libs::Graphics::ButtonPrompts {

// Texture cache: a texture is about to be uploaded from [address, address + size). Swaps in the
// version for the current device first when the bytes are one of the known textures.
void OnTextureUpload(uint64_t address, uint64_t size);

// Input thread: a key or mouse button (true) or a pad button or trigger (false) was pressed.
void NoteDevice(bool keyboard);

} // namespace Libs::Graphics::ButtonPrompts
