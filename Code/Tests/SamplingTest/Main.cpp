#define NOMINMAX
#include <windows.h>
#include <sampling/Events.h>
#include <sampling/Recorder.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>

using namespace sampling;
namespace
{
  int checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) throw std::runtime_error("Failed at " + std::to_string(__LINE__) + " " #x); } while (0)
  using Bytes = std::vector<unsigned char>;
  template<class T> void Put(Bytes& bytes, size_t at, T value)
  {
    if (at + sizeof(T) > bytes.size()) throw std::runtime_error("bad fixture");
    std::memcpy(bytes.data() + at, &value, sizeof(T));
  }

  void Observation(Events& e, Tick time, Tick ip, Id tid, Id pid, Tick caller = 0, Id flags = 0)
  {
    Bytes b(16);
    Put(b,0,ip);
    Put(b,8,tid);
    b[14] = static_cast<unsigned char>(flags);
    e.Add(Provider::Perf,46,2,time,b);
    if (caller)
    {
      b.resize(32);
      Put(b,0,time);
      Put(b,8,pid);
      Put(b,12,tid);
      Put(b,16,ip);
      Put(b,24,caller);
      e.Add(Provider::Walk,32,2,time+42,b); // stack arrival != original event time
    }
  }

  void Load(Events& e, Tick time, Tick base, Id pid, Build build, unsigned op = 10)
  {
    Bytes b(90);
    Put(b,0,base);
    Put(b,8,Tick(0x10000));
    Put(b,16,pid);
    std::memcpy(b.data()+56,L"Demo.exe",18);
    e.Add(Provider::Image,op,2,time,b);
    if (op == 2) return;
    b.resize(32);
    Put(b,8,pid);
    Put(b,12,build.guid);
    Put(b,28,build.age);
    e.Add(Provider::Debug,0x24,0,time,b);
  }

  void Lifetime(Events& e, Tick t, Id pid, Id tid, unsigned op)
  {
    Bytes b(12);
    Put(b,8,pid);
    e.Add(Provider::Process,op,4,t,b);
    Put(b,0,pid);
    Put(b,4,tid);
    e.Add(Provider::Thread,op,3,t,b);
  }

  // Explicit opt-in only. Exercise identity checks against the sibling demo
  // without opening a trace session or using an existing application.
  void Identity()
  {
    wchar_t path[MAX_PATH]{};
    CHECK(GetModuleFileNameW(nullptr,path,MAX_PATH) < MAX_PATH && *path);
    auto demo = std::filesystem::path(path).parent_path() / L"LineDemo.exe";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION pi{};
    CHECK(CreateProcessW(demo.c_str(),nullptr,nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&startup,&pi));
    CloseHandle(pi.hThread);
    Target t{pi.dwProcessId,0,"LineDemo.exe"};
    const bool identified = Identify(t);
    // CreateProcess returns before the loader publishes its module list.
    Image image;
    for (int i=0; i<30 && !image.size && Current(t); ++i)
    {
      Sleep(5);
      image = InspectExecutable(t);
    }
    auto reused = t;
    ++reused.created;
    const bool rejected = !Current(reused) && !InspectExecutable(reused).size;
    const auto status = WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hProcess);
    CHECK(identified && t.created);
    CHECK(image.size && image.build.Valid());
    CHECK(rejected);
    CHECK(status == WAIT_OBJECT_0 && !Current(t));
  }

  void Recording()
  {
    Target target{37, 999, "Demo.exe"};
    Events events(target.pid);
    events.Executable({0x10000, 0x1000, 0, UINT64_MAX, target.name, {{1}, 4}});
    Observation(events, 10, 0x10101, 9, 42, 0x10202);
    Observation(events, 11, 0x10101, 9, 37); // no walk, no proof
    Observation(events, 12, 0x10101, 9, 37, 0x10202);
    Observation(events, 13, 0x10202, 9, 37, 0x30000);
    Observation(events, 14, 0x10101, 9, 42, 0x10202);
    auto trace = TargetResult(events.Finish(1000), target);
    CHECK(trace.error.empty() && trace.processes.size() == 1);
    CHECK(trace.begin == 12 && trace.end == 14);
    auto& p = trace.processes.front();
    CHECK(p.pid == target.pid && p.hits.size() == 2 && p.images.size() == 1);
    CHECK(p.images[0].build.age == 4 && p.hits[0].stacked);
    CHECK(p.points[p.hits[0].path[1]].rva == 0x201);
    CHECK(p.points[p.hits[1].path[0]].rva == 0x202);
    CHECK(p.points[p.hits[1].path[1]].image == sampling::Unknown);
    CHECK(Query(p,12,13).nodes[0].inclusive == 1);
    CHECK(!TargetResult(trace, {38,999,target.name}).error.empty());
    CHECK(!TargetResult(trace, {37,0,target.name}).error.empty());
    trace.processes.emplace_back();
    CHECK(!TargetResult(trace, target).error.empty());
    Target self{GetCurrentProcessId(),0,"SamplingTest.exe"};
    CHECK(!Identify(self) && !Current(self));
    Control control;
    control.cancel = true;
    CHECK(!Record(target,control).error.empty());
    control.cancel = false;
    control.stop = true;
    CHECK(!Record(target,control).error.empty());
    const auto status = Availability();
    std::printf("Recorder preflight: %s\n", status.empty() ? "eligible, not started" : status.c_str());
  }

  void Decode()
  {
    Events e;
    constexpr Tick base = 0x140000000;
    Lifetime(e,1,8,3,1);
    Load(e,2,base,8,{{1},5});
    Observation(e,8,base+40,3,8,base+56);
    Observation(e,9,base+40,3,8);
    Observation(e,7,base+42,3,8,base+56);
    Observation(e,10,base+40,3,8,0,3);
    Observation(e,11,0xffff800000000000,3,8);
    e.Add(Provider::Walk,32,2,10,Bytes(12));
    e.Add(Provider::Perf,36,2,10,Bytes(16));
    Load(e,12,base,8,{},2);
    Load(e,13,base,8,{{2},6});
    Observation(e,14,base+40,3,8,base+56);
    Lifetime(e,15,8,3,2);
    Lifetime(e,16,8,3,1);
    Observation(e,17,base+40,3,8);
    Trace t = e.Finish(10000000,2);
    CHECK(t.processes.size()==2 && t.lost==2 && t.skipped==2 && t.malformed==1);
    CHECK(t.begin==7 && t.end==18 && t.processes[1].hits.size()==1);
    auto& p = t.processes.front();
    CHECK(p.hits.size()==4 && p.hits.front().time==7 && p.hits[2].path.size()==1);
    CHECK(p.images.size()==2 && p.images[1].build.age==6 && p.images[0].build.age==5);
    CHECK(p.points[p.hits[1].path[0]].rva==40 && p.points[p.hits[1].path[1]].rva==55);
    CHECK(p.points[p.hits[3].path[0]].image==1);
    CHECK(Label(p,p.hits[1].path[0])=="Demo.exe + 0x28");
    CHECK(t.processes[1].points[0].image==sampling::Unknown);
    CHECK(Query(p,8,9).nodes[0].inclusive==1);
    CHECK(Query(p,9,10).leafOnly==1);
    CHECK(Query(p,10,14).nodes[0].inclusive==0);
    CHECK(Query(p,7,15).nodes[0].children.size()==3);
    Events duplicate;
    Lifetime(duplicate,1,8,3,1);
    Observation(duplicate,5,base+1,3,8,base+2);
    Observation(duplicate,5,base+1,3,8,base+3);
    auto d=duplicate.Finish(1000);
    CHECK(d.processes[0].hits.size()==2 && !d.processes[0].hits.front().stacked);
    CHECK(!Events{}.Finish(1000).error.empty());
    CHECK(!Import(L"missing.etl").error.empty());
    CHECK(!LocalFile(L"\\\\invalid\\share\\test.pdb",100));

    Events wide;
    constexpr Tick epoch = 1ull << 42;
    Lifetime(wide,epoch,9,4,1);
    Load(wide,epoch+1,base,9,{{11},2});
    Load(wide,epoch+2,base+(1ull<<32),9,{{12},3});
    Observation(wide,epoch+3,base+5,4,9,base+(1ull<<32)+6);
    Lifetime(wide,epoch+4,9,4,2);
    auto both=wide.Finish(10000000);
    const auto& loaded=both.processes.at(0);
    CHECK(loaded.points[0].image==0 && loaded.points[1].image==1);
    CHECK(loaded.images[0].build.age==2 && loaded.images[1].build.age==3);
    CHECK(Query(loaded,epoch+3,epoch+4).nodes.size()==3);
  }

  void Analysis()
  {
    auto t = Demo();
    auto& p = t.processes[0];
    const auto first = Query(p,0,300), second = Query(p,300,600);
    const auto& a = first.nodes[2];
    const auto& b = second.nodes[2];
    CHECK(first.nodes[0].inclusive==240 && Query(p,600,700).nodes.size()==1);
    CHECK(a.self==60 && a.inclusive==240);
    CHECK(a.lines.at({0,23}).self==54 && Hot(a,a.lines.at({0,23}),true));
    CHECK(a.lines.at({0,24}).self==0 && a.lines.at({0,24}).inclusive==150);
    CHECK(!Hot(a,a.lines.at({0,24}),true));
    CHECK(b.lines.at({0,26}).self==42 && Hot(b,b.lines.at({0,26}),true));
    CHECK(!Hot(b,b.lines.at({0,26}),false));
    CHECK(!Hot(second.nodes[4],{30,30},true));
    CHECK(Hot(Node{{50,50}}, {30,30},true) && !Hot(Node{{50,50}}, {29,29},true));
    CHECK(!Hot(Node{{49,49}}, {49,49},true));
    p.points[1].ambiguous=true;
    const auto uncertain=Query(p,300,600);
    CHECK(uncertain.nodes[2].ambiguous==42 && uncertain.nodes[2].lines.at({sampling::Unknown,0}).self==42);
    CHECK(!Hot(uncertain.nodes[2],{60,60},true));
    p.hits={{1,2,{0,0},true},{2,2,{1,0},true}};
    p.points[1].image=1;
    const auto repeated=Query(p,1,3);
    CHECK(repeated.nodes[1].children.size()==2 && repeated.nodes[1].self==0 && repeated.nodes[1].inclusive==2);
    bool block=false;
    auto tokens = Highlight("const unsigned k = 0xffu; /*",block);
    CHECK(block && tokens.front().ink==Ink::Keyword && tokens[2].ink==Ink::Type);
    CHECK(std::any_of(tokens.begin(),tokens.end(),[](Token x){return x.ink==Ink::Number && x.text=="0xffu";}));
    tokens=Highlight("x */ \"//\" // return",block);
    CHECK(!block && tokens.front().ink==Ink::Comment && tokens[2].ink==Ink::String && tokens.back().ink==Ink::Comment);
  }

  // Read only the trusted PlasmaBuild demo artifact, without loading/executing it.
  void Symbols(const std::filesystem::path& exe, const std::filesystem::path& pdb, const std::filesystem::path& cpp)
  {
    std::ifstream input(exe,std::ios::binary);
    CHECK(input.good());
    Bytes bytes(std::istreambuf_iterator<char>{input},std::istreambuf_iterator<char>{});
    auto read = [&]<class T>(size_t offset, T& value) {
      CHECK(offset <= bytes.size() && bytes.size()-offset >= sizeof(T));
      std::memcpy(&value, bytes.data()+offset,sizeof(T));
    };
    IMAGE_DOS_HEADER dos;
    read(0,dos);
    IMAGE_NT_HEADERS64 nt;
    read(dos.e_lfanew,nt);
    CHECK(nt.Signature==IMAGE_NT_SIGNATURE && nt.FileHeader.Machine==IMAGE_FILE_MACHINE_AMD64);
    const auto& dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    Build build;
    for (unsigned i=0;i<nt.FileHeader.NumberOfSections;++i)
    {
      IMAGE_SECTION_HEADER section;
      read(dos.e_lfanew+sizeof(nt)+i*sizeof(section),section);
      if (dir.VirtualAddress < section.VirtualAddress || dir.VirtualAddress-section.VirtualAddress >= section.SizeOfRawData) continue;
      const size_t pos = section.PointerToRawData + (dir.VirtualAddress-section.VirtualAddress);
      for (size_t j=0;j<dir.Size/sizeof(IMAGE_DEBUG_DIRECTORY);++j)
      {
        IMAGE_DEBUG_DIRECTORY d;
        read(pos+j*sizeof(d),d);
        if (d.Type!=IMAGE_DEBUG_TYPE_CODEVIEW || d.SizeOfData<24) continue;
        DWORD magic;
        read(d.PointerToRawData,magic);
        CHECK(magic==0x53445352);
        read(d.PointerToRawData+4,build.guid);
        read(d.PointerToRawData+20,build.age);
      }
    }
    CHECK(build.Valid() && HasDia());
    Events e;
    const auto base=nt.OptionalHeader.ImageBase;
    Lifetime(e,1,8,3,1);
    Load(e,2,base,8,build);
    // Synthetic IP sweep within the first 8 KiB of code. No processor sampling.
    for (unsigned i=0;i<8192;i++) Observation(e,5+i,base+nt.OptionalHeader.BaseOfCode+i,3,8);
    auto trace=e.Finish(1000);
    auto& p=trace.processes.at(0);
    auto& identity=p.images.at(0).build;
    CHECK(identity==build);
    ++identity.age;
    CHECK(Resolve(p,0,pdb).find("mismatch")!=std::string::npos);
    identity=build;
    identity.guid[0]^=1;
    CHECK(Resolve(p,0,pdb).find("mismatch")!=std::string::npos);
    identity=build;
    CHECK(Resolve(p,0,pdb).empty());
    for (const auto& name : {"Run","Mix","Fold"})
    {
      const auto it=std::find_if(p.points.begin(),p.points.end(),[&](const Point& a){return a.function==name && a.line && !a.ambiguous;});
      if(it==p.points.end())
      {
        for(const auto& a:p.points)
          if(a.function==name) std::printf("%s %llx line %u ambiguous %d\n",name,a.rva,a.line,int(a.ambiguous));
      }
      CHECK(it!=p.points.end());
      auto& file=p.files.at(it->file);
      CHECK(file.lines.empty());
      CHECK(OpenSource(file,cpp).empty());
      CHECK(it->line<=file.lines.size());
      std::printf("DIA verified %s mapped to %s line %u\n",name,file.name.c_str(),it->line);
      auto mismatch=file;
      mismatch.digest[0]^=1;
      CHECK(!OpenSource(mismatch,cpp).empty() && mismatch.lines.empty());
      file.lines.clear();
    }
  }
}

int wmain(int argc,wchar_t** argv)
{
  try
  {
    Decode();
    Recording();
    Analysis();
    if (argc==4) Symbols(argv[1],argv[2],argv[3]);
    else if (argc==2 && std::wstring_view(argv[1])==L"--identity") Identity();
    else if (argc!=1) throw std::runtime_error("SamplingTest [--identity | LineDemo.exe LineDemo.pdb main.cpp]");
    std::printf("%d checks passed (%s)\n",checks,argc==4?"including native DIA":"fixtures only");
    return 0;
  }
  catch (const std::exception& e)
  {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
  }
}
