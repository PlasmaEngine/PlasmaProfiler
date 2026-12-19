#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <sampling/Sampling.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <set>

#if __has_include(<dia2.h>)
#  include <wrl/client.h>
#  include <dia2.h>
#endif

namespace sampling
{
  namespace fs = std::filesystem;

  bool LocalFile(const fs::path& path, std::uintmax_t limit)
  {
    std::error_code ec;
    if (path.empty() || path.native().starts_with(L"\\\\") || path.native().starts_with(L"//")) return false;
    const auto full = fs::absolute(path, ec).lexically_normal();
    if (ec || full.root_name().native().size() != 2 || full.root_name().native()[1] != L':' ||
        full.relative_path().native().find(L':') != std::wstring::npos || GetDriveTypeW(full.root_path().c_str()) != DRIVE_FIXED)
      return false;
    auto current = full.root_path();
    for (const auto& part : full.relative_path())
    {
      current /= part;
      const auto flags = GetFileAttributesW(current.c_str());
      if (flags == INVALID_FILE_ATTRIBUTES || (flags & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
          FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))) return false;
    }
    return fs::is_regular_file(full, ec) && fs::file_size(full, ec) <= limit && !ec;
  }

  std::string OpenSource(File& file, const fs::path& path)
  {
    file.lines.clear();
    if (!LocalFile(path, 4 << 20)) return "Select a local source file under 4 MiB. Links and remote files are disabled.";
    const auto algorithm = file.algorithm == 3 ? BCRYPT_SHA256_ALGORITHM :
                           file.algorithm == 2 ? BCRYPT_SHA1_ALGORITHM :
                           file.algorithm == 1 ? BCRYPT_MD5_ALGORITHM : nullptr;
    if (!algorithm || file.digest.empty()) return "No supported source checksum. Showing line numbers only.";
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > (4 << 20)) return "Could not read the source file.";
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!input.seekg(0).read(bytes.data(), bytes.size())) return "Source read failed.";
    BCRYPT_ALG_HANDLE provider{};
    if (BCryptOpenAlgorithmProvider(&provider, algorithm, nullptr, 0) < 0) return "Checksum algorithm unavailable.";
    std::vector<unsigned char> digest(file.digest.size());
    const auto status = BCryptHash(provider, nullptr, 0, reinterpret_cast<PUCHAR>(bytes.data()),
      static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(provider, 0);
    if (status < 0 || digest != file.digest) return "Source checksum mismatch. Choose the exact file from this build.";
    if (bytes.find('\0') != bytes.npos || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0))
      return "Verified file is not UTF-8 text.";
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0, 3);
    std::istringstream stream(std::move(bytes));
    std::string line;
    while (std::getline(stream, line))
    {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      file.lines.push_back(std::move(line));
    }
    return {};
  }

#if __has_include(<dia2.h>)
  namespace
  {
    using Microsoft::WRL::ComPtr;

    // Do not use a search path, a registered COM server, a directory in the trace
    // or the PDB's embedded source commands. Only use an installed DIA SDK.
    HMODULE Dia()
    {
      static HMODULE dll = []() -> HMODULE {
        wchar_t root[MAX_PATH]{};
        const auto n = GetEnvironmentVariableW(L"ProgramFiles", root, MAX_PATH);
        if (!n || n >= MAX_PATH) return nullptr;
        for (auto version : {L"18", L"2022"})
          for (auto edition : {L"Enterprise", L"Professional", L"Community", L"BuildTools"})
          {
            auto path = fs::path(root) / L"Microsoft Visual Studio" / version / edition / L"DIA SDK/bin/amd64/msdia140.dll";
            if (LocalFile(path, 64 << 20))
              if (auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
                return module;
          }
        return nullptr;
      }();
      return dll;
    }

    std::string Utf8(BSTR text)
    {
      if (!text) return {};
      const int len = static_cast<int>(SysStringLen(text));
      std::string out(WideCharToMultiByte(CP_UTF8, 0, text, len, nullptr, 0, nullptr, nullptr), '\0');
      WideCharToMultiByte(CP_UTF8, 0, text, len, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
      SysFreeString(text);
      return out;
    }

    struct Resolver
    {
      ComPtr<IDiaSession> session;
      std::map<DWORD, Id> files;
      std::set<DWORD> checked, shared;

      // A one-byte DIA lookup can hide a zero-length sequence point sharing
      // the same address. Check the function's descriptors once as well.
      bool SharedLine(DWORD entry, DWORD length, DWORD address)
      {
        if (checked.insert(entry).second)
        {
          ComPtr<IDiaEnumLineNumbers> all;
          LONG count = 0;
          if (session->findLinesByRVA(entry,length,&all) == S_OK && all->get_Count(&count) == S_OK)
          {
            std::set<DWORD> seen;
            for (LONG i = 0; i < count; ++i)
            {
              ComPtr<IDiaLineNumber> line;
              DWORD at = 0;
              if (all->Item(i,&line) == S_OK && line->get_relativeVirtualAddress(&at) == S_OK && !seen.insert(at).second)
                shared.insert(at);
            }
          }
        }
        return shared.contains(address);
      }

      void Lookup(Process& p, Point& point)
      {
        const auto rva = static_cast<DWORD>(point.rva);
        ComPtr<IDiaSymbol> fn;
        DWORD start = 0;
        ULONGLONG length = 0;
        if (session->findSymbolByRVA(rva, SymTagFunction, &fn) != S_OK ||
            fn->get_relativeVirtualAddress(&start) != S_OK || fn->get_length(&length) != S_OK ||
            rva < start || rva - start >= length) return;
        BSTR label = nullptr;
        fn->get_name(&label);
        point.function = Utf8(label);
        point.entry = start;

        ComPtr<IDiaEnumSymbols> inlines;
        LONG count = 0;
        const auto inlineResult = session->findInlineFramesByRVA(fn.Get(), rva, &inlines);
        if (FAILED(inlineResult) || (inlines && (inlines->get_Count(&count) != S_OK || count)))
        {
          point.ambiguous = true; // physical function only, don't invent inline costs
          return;
        }
        ComPtr<IDiaEnumLineNumbers> lines;
        if (session->findLinesByRVA(rva, 1, &lines) != S_OK || lines->get_Count(&count) != S_OK || count == 0) return;
        if (count != 1) { point.ambiguous = true; return; }
        ComPtr<IDiaLineNumber> ln;
        DWORD line = 0, last = 0, extent = 0;
        if (lines->Item(0, &ln) != S_OK || ln->get_lineNumber(&line) != S_OK || !line ||
            ln->get_lineNumberEnd(&last) != S_OK || line != last || ln->get_relativeVirtualAddress(&start) != S_OK ||
            ln->get_length(&extent) != S_OK || rva < start || rva - start >= extent ||
            length > UINT32_MAX || SharedLine(point.entry,static_cast<DWORD>(length),start))
        {
          point.ambiguous = true;
          return;
        }
        ComPtr<IDiaSourceFile> file;
        DWORD key = 0;
        if (ln->get_sourceFile(&file) != S_OK || file->get_uniqueId(&key) != S_OK) return;
        auto [it, added] = files.try_emplace(key, static_cast<Id>(p.files.size()));
        if (added)
        {
          File& f = p.files.emplace_back();
          BSTR name = nullptr;
          file->get_fileName(&name);
          f.name = Utf8(name);
          f.name.erase(0, f.name.find_last_of("\\/") + 1);
          DWORD type = 0, size = 0;
          BYTE hash[64]{};
          if (file->get_checksumType(&type) == S_OK && file->get_checksum(sizeof(hash), &size, hash) == S_OK &&
              ((type == 1 && size == 16) || (type == 2 && size == 20) || (type == 3 && size == 32)))
          {
            f.algorithm = type;
            f.digest.assign(hash, hash + size);
          }
        }
        point.file = it->second;
        point.line = line;
      }
    };
  }

  bool HasDia() { return Dia() != nullptr; }

  std::string Resolve(Process& process, Id image, const fs::path& pdb)
  {
    if (image >= process.images.size() || !process.images[image].build.Valid())
      return "The trace lacks a unique RSDS identity for this image. Keeping offsets.";
    if (!LocalFile(pdb, 4ull << 30)) return "Select a local linker PDB. Links and remote paths are disabled.";
    if (!HasDia()) return "Local x64 DIA SDK unavailable. Keeping module offsets.";
    struct Apartment
    {
      HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE) return "Unable to initialize DIA.";
    const auto get = reinterpret_cast<HRESULT (WINAPI*)(REFCLSID, REFIID, void**)>(GetProcAddress(Dia(), "DllGetClassObject"));
    ComPtr<IClassFactory> factory;
    ComPtr<IDiaDataSource> data;
    if (!get || FAILED(get(__uuidof(DiaSource), IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&data)))) return "Could not create the local DIA reader.";
    const auto& build = process.images[image].build;
    GUID guid;
    std::memcpy(&guid, build.guid.data(), sizeof(guid));
    const auto status = data->loadAndValidateDataFromPdb(pdb.c_str(), &guid, 0, build.age);
    if (status == E_PDB_INVALID_SIG || status == E_PDB_INVALID_AGE) return "PDB GUID or age mismatch. Choose the original linker PDB.";
    Resolver resolver;
    if (status != S_OK || data->openSession(&resolver.session) != S_OK) return "Cannot read this PDB. Use a full native linker PDB.";
    for (auto& point : process.points)
      if (point.image == image)
      {
        point = Point{image, point.rva};
        resolver.Lookup(process, point);
      }
    return {};
  }
#else
  bool HasDia() { return false; }
  std::string Resolve(Process&, Id, const fs::path&) { return "This build has no DIA SDK. Keeping module offsets."; }
#endif
}
