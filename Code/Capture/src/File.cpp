#include <pprf/Capture.h>
#include <zstd.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace pprf
{
  namespace
  {
    using Bytes = std::vector<std::uint8_t>;
    using Path = std::filesystem::path;
    constexpr std::uint32_t MaxV3Bytes = 512u << 20;

    // v2: "PPRF", u32 version, packets. v3 adds u32 codec and u32 decoded length.
    // All integers are little endian. TCP never uses either file header.
    std::uint32_t ReadWord(std::istream& file)
    {
      std::uint8_t bytes[4];
      if (!file.read(reinterpret_cast<char*>(bytes), 4))
        throw std::runtime_error("Incomplete .plprof header.");
      return bytes[0] | (bytes[1] << 8) | (bytes[2] << 16) | (std::uint32_t(bytes[3]) << 24);
    }

    void CheckZstd(std::size_t result)
    {
      if (ZSTD_isError(result))
        throw std::runtime_error(std::string("Zstd error: ") + ZSTD_getErrorName(result));
    }

    Bytes ReadPackets(const Path& path, Capture* streaming = nullptr)
    {
      std::ifstream file(path, std::ios::binary | std::ios::ate);
      if (!file)
        throw std::runtime_error("Cannot open the capture. Check its location and permissions.");
      const auto length = file.tellg();
      file.seekg(0);
      if (ReadWord(file) != FileMagic)
        throw std::runtime_error("This file is not a Plasma Profiler capture.");
      const auto version = ReadWord(file);
      if (version != 2 && version != 3)
        throw std::runtime_error("Unsupported PPRF file version " + std::to_string(version) + ". Expected 2 or 3.");
      const auto codec = version == 3 ? ReadWord(file) : 0;
      const auto decoded = version == 3 ? ReadWord(file) : 0;
      const auto remaining = length - file.tellg();
      if (remaining < 0 || codec > 1)
        throw std::runtime_error("Invalid file length or unsupported PPRF codec.");
      const auto size = static_cast<std::size_t>(remaining);
      // Raw v2 files have no envelope size ceiling. In the normal opener,
      // feed bounded chunks so skipped extensions cost no file-sized buffer.
      // Repack still needs the exact original byte sequence.
      if (streaming && version == 2)
      {
        Bytes chunk(256 * 1024);
        for (std::size_t offset = 0; offset < size;)
        {
          const auto count = std::min(chunk.size(), size - offset);
          if (!file.read(reinterpret_cast<char*>(chunk.data()), count))
            throw std::runtime_error("The capture could not be read completely.");
          const auto result = streaming->Feed({chunk.data(), count});
          if (!result.Ok())
            throw std::runtime_error(result.error == DecodeError::WrongVersion ? "Unsupported packet version." : "Malformed packet.");
          offset += count;
        }
        if (streaming->HasPartialPacket())
          throw std::runtime_error("Incomplete packet at end of capture.");
        return {};
      }
      if (version == 3 && (decoded == 0 || decoded > MaxV3Bytes ||
          (codec == 0 ? size != decoded : size > ZSTD_compressBound(decoded))))
        throw std::runtime_error("Invalid v3 capture length (maximum decoded size is 512 MiB).");

      Bytes body(size);
      if (!file.read(reinterpret_cast<char*>(body.data()), size))
        throw std::runtime_error("The capture could not be read completely.");
      if (codec == 0)
        return body;

      // One standard, checksummed frame with a known length. Reject extra frames and
      // trailing data before allocating the output. One-shot decode uses the output as its window.
      if (size < 5 || !(body[4] & 4) || ZSTD_getFrameContentSize(body.data(), size) != decoded ||
          ZSTD_findFrameCompressedSize(body.data(), size) != size)
        throw std::runtime_error("Invalid or incomplete zstd frame. Expected one checksummed frame matching the header.");
      Bytes packets(decoded);
      const auto written = ZSTD_decompress(packets.data(), packets.size(), body.data(), size);
      CheckZstd(written);
      if (written != decoded)
        throw std::runtime_error("The zstd frame has the wrong decoded length.");
      return packets;
    }

    void Validate(std::span<const std::uint8_t> packets, Capture& capture)
    {
      const auto result = Decode(packets, capture);
      if (!result.Ok() || result.consumed != packets.size())
      {
        const char* why = result.error == DecodeError::WrongVersion ? "Unsupported packet version" :
          result.error == DecodeError::Malformed ? "Malformed packet" : "Incomplete packet";
        throw std::runtime_error(why + std::string(" at decoded byte ") + std::to_string(result.consumed) + ".");
      }
      if (!capture.HasHello())
        throw std::runtime_error("Missing Hello packet. Check that the capture finished writing.");
    }

    void WriteFile(const Path& path, const Bytes& packets, FileFormat format)
    {
      if (format != FileFormat::V2 && packets.size() > MaxV3Bytes)
        throw std::runtime_error("This capture exceeds the v3 limit of 512 MiB. Save as v2 instead.");
      Bytes header;
      Writer w(header);
      w.U32(FileMagic);
      w.U32(format == FileFormat::V2 ? 2 : 3);
      if (format != FileFormat::V2)
      {
        w.U32(format == FileFormat::V3Zstd ? 1 : 0);
        w.U32(static_cast<std::uint32_t>(packets.size()));
      }

      Bytes compressed;
      if (format == FileFormat::V3Zstd)
      {
        std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), ZSTD_freeCCtx);
        if (!ctx)
          throw std::bad_alloc();
        CheckZstd(ZSTD_CCtx_setParameter(ctx.get(), ZSTD_c_checksumFlag, 1));
        compressed.resize(ZSTD_compressBound(packets.size()));
        const auto size = ZSTD_compress2(ctx.get(), compressed.data(), compressed.size(), packets.data(), packets.size());
        CheckZstd(size);
        compressed.resize(size);
      }

      const auto& body = format == FileFormat::V3Zstd ? compressed : packets;
      std::ofstream file(path, std::ios::binary | std::ios::trunc);
      file.write(reinterpret_cast<const char*>(header.data()), header.size());
      file.write(reinterpret_cast<const char*>(body.data()), body.size());
      file.close();
      if (!file)
        throw std::runtime_error("Cannot write the capture. Check permissions and available space.");
    }

    template<class F>
    bool TryFile(std::string* error, F operation)
    {
      try
      {
        operation();
        return true;
      }
      catch (const std::exception& e)
      {
        if (error)
          *error = e.what();
        return false;
      }
    }
  } // namespace

  std::optional<Capture> Capture::Load(const Path& path, std::string* error)
  {
    std::optional<Capture> capture;
    if (!TryFile(error, [&] {
          Capture& model = capture.emplace();
          Validate(ReadPackets(path, &model), model);
        }))
      return std::nullopt;
    return capture;
  }

  bool Capture::Save(const Path& path, std::string* error, FileFormat format) const
  {
    return TryFile(error, [&] {
      Bytes packets;
      Encode(packets);
      WriteFile(path, packets, format);
    });
  }

  bool Capture::Repack(const Path& source, const Path& destination, FileFormat format, std::string* error)
  {
    return TryFile(error, [&] {
      if (std::filesystem::exists(destination) && std::filesystem::equivalent(source, destination))
        throw std::runtime_error("Choose a different output file to keep the original capture.");
      auto packets = ReadPackets(source);
      Capture validation;
      Validate(packets, validation);
      WriteFile(destination, packets, format);
    });
  }
} // namespace pprf
