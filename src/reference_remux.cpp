#include "reference_remux.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#endif

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

namespace fs = std::filesystem;

namespace {
void checkAv(int result, const char* action) {
	if (result >= 0)
		return;
	char message[AV_ERROR_MAX_STRING_SIZE];
	av_strerror(result, message, sizeof(message));
	throw std::runtime_error(std::string(action) + ": " + message);
}

struct InputDeleter {
	void operator()(AVFormatContext* context) const {
		avformat_close_input(&context);
	}
};

struct OutputDeleter {
	void operator()(AVFormatContext* context) const {
		if (context->pb)
			avio_closep(&context->pb);
		avformat_free_context(context);
	}
};

struct PacketDeleter {
	void operator()(AVPacket* packet) const {
		av_packet_free(&packet);
	}
};

fs::path createReferenceDirectory() {
	const auto parent = fs::temp_directory_path();
#ifdef _WIN32
	// A remux can contain private recordings even when TEMP points to a shared folder.
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
	        L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr))
		throw std::system_error(GetLastError(), std::system_category(),
		                        "Could not prepare permissions for the temporary reference");
	const std::unique_ptr<void, decltype(&LocalFree)> owned_descriptor(descriptor, LocalFree);
	SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
	std::random_device random;
	for (int attempt = 0; attempt < 32; ++attempt) {
		auto directory = parent / ("untrunc-reference-" + std::to_string(random()));
		if (CreateDirectoryW(directory.c_str(), &security))
			return directory;
		const DWORD error = GetLastError();
		if (error != ERROR_ALREADY_EXISTS)
			throw std::system_error(error, std::system_category(),
			                        "Could not create a temporary reference directory");
	}
	throw std::runtime_error("Could not create a temporary reference directory");
#else
	auto pattern = (parent / "untrunc-reference-XXXXXX").string();
	if (!mkdtemp(pattern.data()))
		throw std::system_error(errno, std::generic_category(),
		                        "Could not create a temporary reference directory");
	return fs::path(std::move(pattern));
#endif
}
}

ReferenceRemux::ReferenceRemux(const std::string& extension, bool quicktime)
	: quicktime_(quicktime) {
	const auto filename = fs::u8path("reference" + extension);
	directory_ = createReferenceDirectory();
	try {
		file_ = directory_ / filename;
	} catch (...) {
		std::error_code error;
		fs::remove(directory_, error);
		throw;
	}
}

ReferenceRemux::~ReferenceRemux() {
	std::error_code error;
	fs::remove(file_, error);
	fs::remove(directory_, error);
}

std::string ReferenceRemux::write(const std::string& source) const {
	const auto source_path = fs::absolute(fs::u8path(source));
	if (!fs::is_regular_file(source_path))
		throw std::runtime_error("The reference must be a complete local recording");

#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(58, 9, 100)
	av_register_all();
#endif

	AVFormatContext* source_context = nullptr;
	auto* mov_format = av_find_input_format("mov");
	if (!mov_format)
		throw std::runtime_error("This FFmpeg build has no MOV demuxer");
	const auto source_name = source_path.u8string();
	checkAv(avformat_open_input(&source_context, source_name.c_str(), mov_format, nullptr), "Could not open reference");
	const std::unique_ptr<AVFormatContext, InputDeleter> input(source_context);
	checkAv(avformat_find_stream_info(input.get(), nullptr), "Could not read reference streams");

	const auto target_path = file_.u8string();
	const char* format = quicktime_ ? "mov" : "mp4";
	AVFormatContext* target_context = nullptr;
	checkAv(avformat_alloc_output_context2(&target_context, nullptr, format, target_path.c_str()),
	        "Could not create a regular MP4 reference");
	const std::unique_ptr<AVFormatContext, OutputDeleter> output(target_context);

	checkAv(av_dict_copy(&output->metadata, input->metadata, 0), "Could not copy reference metadata");
	for (unsigned i = 0; i < input->nb_streams; ++i) {
		const auto* from = input->streams[i];
		auto* to = avformat_new_stream(output.get(), nullptr);
		if (!to)
			throw std::runtime_error("Could not allocate reference stream");
		checkAv(avcodec_parameters_copy(to->codecpar, from->codecpar), "Could not copy reference stream parameters");
		to->codecpar->codec_tag = 0;
		to->time_base = from->time_base;
		to->disposition = from->disposition;
		to->sample_aspect_ratio = from->sample_aspect_ratio;
		checkAv(av_dict_copy(&to->metadata, from->metadata, 0), "Could not copy reference stream metadata");

#if LIBAVFORMAT_VERSION_MAJOR < 61 || (defined(FF_API_AVSTREAM_SIDE_DATA) && FF_API_AVSTREAM_SIDE_DATA)
		for (int index = 0; index < from->nb_side_data; ++index) {
			const auto& side = from->side_data[index];
			if (side.size == 0)
				continue;
			auto* copy = av_stream_new_side_data(to, side.type, side.size);
			if (!copy)
				throw std::runtime_error("Could not copy reference stream side data");
			std::memcpy(copy, side.data, side.size);
		}
#endif
	}

	checkAv(avio_open(&output->pb, target_path.c_str(), AVIO_FLAG_WRITE), "Could not open remuxed reference");
	checkAv(avformat_write_header(output.get(), nullptr), "Could not write reference header");
	const std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
	if (!packet)
		throw std::runtime_error("Could not allocate reference packet");

	int result;
	while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
		const int index = packet->stream_index;
		av_packet_rescale_ts(packet.get(), input->streams[index]->time_base, output->streams[index]->time_base);
		packet->pos = -1;
		checkAv(av_interleaved_write_frame(output.get(), packet.get()), "Could not write reference packet");
	}
	if (result != AVERROR_EOF)
		checkAv(result, "Could not read reference packet");

	checkAv(av_write_trailer(output.get()), "Could not finish remuxed reference");
	checkAv(avio_closep(&output->pb), "Could not close remuxed reference");
	return target_path;
}
