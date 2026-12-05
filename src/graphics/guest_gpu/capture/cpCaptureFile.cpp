#include "graphics/guest_gpu/capture/cpCaptureFile.h"

#include <zstd.h>

#include <algorithm>
#include <cstring>

namespace Libs::Graphics::CpCapture {

Writer::~Writer() {
	if (m_out != nullptr) {
		(void)Close();
	}
}

bool Writer::Open(const std::string& path, int level) {
	m_out = std::fopen(path.c_str(), "wb");
	if (m_out == nullptr) {
		return false;
	}
	auto* stream = ZSTD_createCStream();
	m_stream     = stream;
	ZSTD_CCtx_setParameter(stream, ZSTD_c_compressionLevel, level);
	m_buffer.resize(ZSTD_CStreamOutSize());
	m_failed = false;
	return true;
}

void Writer::Feed(const void* data, uint64_t size) {
	auto*          stream = static_cast<ZSTD_CStream*>(m_stream);
	ZSTD_inBuffer  input {data, static_cast<size_t>(size), 0};
	while (input.pos < input.size && !m_failed) {
		ZSTD_outBuffer output {m_buffer.data(), m_buffer.size(), 0};
		const auto     result = ZSTD_compressStream2(stream, &output, &input, ZSTD_e_continue);
		if (ZSTD_isError(result) != 0 || std::fwrite(m_buffer.data(), 1, output.pos, m_out) != output.pos) {
			m_failed = true;
		}
		m_file += output.pos;
	}
	m_raw += size;
}

void Writer::Flush(bool end) {
	auto*         stream = static_cast<ZSTD_CStream*>(m_stream);
	ZSTD_inBuffer input {nullptr, 0, 0};
	for (;;) {
		ZSTD_outBuffer output {m_buffer.data(), m_buffer.size(), 0};
		const auto     left = ZSTD_compressStream2(stream, &output, &input, end ? ZSTD_e_end : ZSTD_e_flush);
		if (ZSTD_isError(left) != 0 || std::fwrite(m_buffer.data(), 1, output.pos, m_out) != output.pos) {
			m_failed = true;
			return;
		}
		m_file += output.pos;
		if (left == 0) {
			return;
		}
	}
}

void Writer::Put(Record kind, const void* payload, uint64_t size) {
	Put(kind, payload, size, nullptr, 0);
}

void Writer::Put(Record kind, const void* head, uint64_t head_size, const void* tail, uint64_t tail_size) {
	if (m_out == nullptr) {
		return;
	}
	RecordHeader header;
	header.kind = kind;
	header.size = head_size + tail_size;
	Feed(&header, sizeof(header));
	if (head_size != 0) {
		Feed(head, head_size);
	}
	if (tail_size != 0) {
		Feed(tail, tail_size);
	}
}

void Writer::EndFrame() {
	if (m_out != nullptr) {
		Flush(true);
	}
}

bool Writer::Close() {
	if (m_out == nullptr) {
		return false;
	}
	Flush(true);
	ZSTD_freeCStream(static_cast<ZSTD_CStream*>(m_stream));
	m_stream     = nullptr;
	const bool closed = std::fclose(m_out) == 0;
	m_out        = nullptr;
	return closed && !m_failed;
}

Reader::~Reader() {
	if (m_stream != nullptr) {
		ZSTD_freeDStream(static_cast<ZSTD_DStream*>(m_stream));
	}
	if (m_in != nullptr) {
		std::fclose(m_in);
	}
}

bool Reader::Open(const std::string& path) {
	m_in = std::fopen(path.c_str(), "rb");
	if (m_in == nullptr) {
		return false;
	}
	m_stream = ZSTD_createDStream();
	m_input.resize(ZSTD_DStreamInSize());
	m_output.resize(ZSTD_DStreamOutSize());
	return true;
}

bool Reader::Read(void* data, uint64_t size) {
	auto*    destination = static_cast<uint8_t*>(data);
	uint64_t done        = 0;
	while (done < size) {
		if (m_output_pos < m_output_size) {
			const auto bytes = std::min(size - done, m_output_size - m_output_pos);
			std::memcpy(destination + done, m_output.data() + m_output_pos, bytes);
			m_output_pos += bytes;
			done += bytes;
			continue;
		}
		if (m_input_pos == m_input_size) {
			if (m_eof) {
				return false;
			}
			m_input_size = std::fread(m_input.data(), 1, m_input.size(), m_in);
			m_input_pos  = 0;
			if (m_input_size == 0) {
				m_eof = true;
				continue;
			}
		}
		ZSTD_inBuffer  input {m_input.data(), static_cast<size_t>(m_input_size), static_cast<size_t>(m_input_pos)};
		ZSTD_outBuffer output {m_output.data(), m_output.size(), 0};
		const auto     result = ZSTD_decompressStream(static_cast<ZSTD_DStream*>(m_stream), &output, &input);
		if (ZSTD_isError(result) != 0) {
			m_failed = true;
			return false;
		}
		m_input_pos   = input.pos;
		m_output_pos  = 0;
		m_output_size = output.pos;
	}
	return true;
}

bool Reader::Next(RecordHeader* header, std::vector<uint8_t>* payload) {
	if (m_in == nullptr || m_failed) {
		return false;
	}
	if (!Read(header, sizeof(*header))) {
		return false;
	}
	payload->resize(header->size);
	if (header->size != 0 && !Read(payload->data(), header->size)) {
		m_failed = true;
		return false;
	}
	return true;
}

bool DecodeFrame(std::FILE* file, uint64_t offset, uint64_t size, std::vector<uint8_t>* out) {
	std::vector<uint8_t> input(size);
#if defined(_WIN32)
	const bool placed = _fseeki64(file, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
	const bool placed = fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
	if (!placed || std::fread(input.data(), 1, size, file) != size) {
		return false;
	}
	auto* stream = ZSTD_createDStream();
	out->clear();
	ZSTD_inBuffer in {input.data(), input.size(), 0};
	bool          ok = true;
	for (;;) {
		const auto at = out->size();
		out->resize(at + ZSTD_DStreamOutSize());
		ZSTD_outBuffer output {out->data() + at, ZSTD_DStreamOutSize(), 0};
		const auto     left = ZSTD_decompressStream(stream, &output, &in);
		out->resize(at + output.pos);
		if (ZSTD_isError(left) != 0) {
			ok = false;
			break;
		}
		if (left == 0 && in.pos == in.size) {
			break;
		}
		if (output.pos == 0 && in.pos == in.size) {
			ok = false; // the frame ends early
			break;
		}
	}
	ZSTD_freeDStream(stream);
	return ok;
}

bool RecordCursor::Next(RecordHeader* header, const uint8_t** payload) {
	if (m_at == m_bytes.size()) {
		return false;
	}
	if (m_bytes.size() - m_at < sizeof(*header)) {
		m_truncated = true;
		return false;
	}
	std::memcpy(header, m_bytes.data() + m_at, sizeof(*header));
	m_at += sizeof(*header);
	if (m_bytes.size() - m_at < header->size) {
		m_truncated = true;
		return false;
	}
	*payload = m_bytes.data() + m_at;
	m_at += header->size;
	return true;
}

} // namespace Libs::Graphics::CpCapture
