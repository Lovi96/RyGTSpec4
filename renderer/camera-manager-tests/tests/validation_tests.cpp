#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>
static unsigned protect_calls{}, fail_protect{}, exchange_calls{}, race_exchange{};
static BOOL WINAPI TestProtect(void* p, SIZE_T n, DWORD flags, DWORD* old) {
    if (++protect_calls == fail_protect) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return VirtualProtect(p, n, flags, old);
}
static void* TestExchange(void* volatile* slot, void* value, void* expected) {
    if (++exchange_calls == race_exchange) *slot = reinterpret_cast<unsigned char*>(expected) + 16;
    return InterlockedCompareExchangePointer(slot, value, expected);
}
#define VirtualProtect TestProtect
#undef InterlockedCompareExchangePointer
#define InterlockedCompareExchangePointer TestExchange
#include "ryty_gpu/ryty_camera_runtime.cpp"
#include "runtime_stubs.h"
#undef VirtualProtect
#undef InterlockedCompareExchangePointer
namespace Ryty::Camera { bool OverlayOpen() { return false; } }
using namespace Ryty::Camera;

// FEAT-GT7-259: room for GT7's converted executable (1.71 maps 0x7c2d000 bytes, 1.73 with a
// mod's sections 0x8168000), not only GT Sport's.
constexpr std::uintptr_t Reserved = 0x9000000;
static bool InspectFixture(std::uintptr_t base, std::uintptr_t at, std::size_t size, bool code) {
    if (!size || at < base || at - base >= Reserved || size > Reserved - (at - base)) return false;
    for (auto cursor = at; cursor < at + size;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info)) ||
            info.AllocationBase != reinterpret_cast<void*>(base) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto flags = info.Protect & 0xff;
        if (flags != PAGE_READWRITE && flags != PAGE_READONLY && flags != PAGE_EXECUTE_READ) return false;
        if (code && flags != PAGE_EXECUTE_READ) return false;
        cursor = (std::min)(at + size, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
    }
    return true;
}
// A game's code and data sections around its camera hooks.
struct Shape { std::uint32_t code_size, data_rva, data_size, image_size; };
constexpr Shape GtsShape{0x2600000, 0x2800000, 0xa00000, 0x3200000};
// GT7: its code from 0x10000, its vtables in the converted executable's .elf2.
constexpr Shape Gt7Shape{0x4f2c000, 0x5010000, 0x572000, 0x5600000};
constexpr Shape Gt7Shape173{0x5238000, 0x5410000, 0x59e000, 0x5a00000};
struct Fixture {
    const Validation::Layout& layout;
    std::uintptr_t base = reinterpret_cast<std::uintptr_t>(VirtualAlloc(nullptr, Reserved, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    explicit Fixture(const Validation::Layout& game = Validation::GtSport, Shape shape = GtsShape) : layout(game) {
        if (!base) std::abort();
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base); dos->e_magic = IMAGE_DOS_SIGNATURE; dos->e_lfanew = 0x80;
        auto& nt = Nt(); nt.Signature = IMAGE_NT_SIGNATURE; nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt.FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64); nt.FileHeader.NumberOfSections = 2;
        nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC; nt.OptionalHeader.SizeOfImage = shape.image_size;
        nt.OptionalHeader.SizeOfHeaders = 0x1000;
        auto* sections = Sections(); sections[0].VirtualAddress = 0x10000; sections[0].Misc.VirtualSize = shape.code_size;
        sections[0].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE;
        sections[1].VirtualAddress = shape.data_rva; sections[1].Misc.VirtualSize = shape.data_size;
        sections[1].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
        for (const auto& s : layout.signatures) std::memcpy(reinterpret_cast<void*>(base + s.rva), s.bytes.data(), s.bytes.size());
        for (const auto& s : layout.sites) *reinterpret_cast<std::uintptr_t*>(base + s.slot) = base + s.original;
        ProtectSections();
    }
    ~Fixture() { VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE); }
    IMAGE_NT_HEADERS64& Nt() { return *reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew); }
    IMAGE_SECTION_HEADER* Sections() { return IMAGE_FIRST_SECTION(&Nt()); }
    void ProtectSections() {
        for (unsigned i = 0; i < Nt().FileHeader.NumberOfSections; ++i) {
            const auto& s = Sections()[i]; DWORD old{};
            const auto protection = s.Characteristics & IMAGE_SCN_MEM_EXECUTE ? PAGE_EXECUTE_READ :
                s.Characteristics & IMAGE_SCN_MEM_WRITE ? PAGE_READWRITE :
                s.Characteristics & IMAGE_SCN_MEM_READ ? PAGE_READONLY : PAGE_NOACCESS;
            if (!VirtualProtect(reinterpret_cast<void*>(base + s.VirtualAddress), s.Misc.VirtualSize, protection, &old)) std::abort();
        }
    }
    template<class T> void Write(std::uintptr_t rva, const T& value) {
        auto* p = reinterpret_cast<void*>(base + rva); DWORD old{}, ignored{};
        if (!VirtualProtect(p, sizeof(T), PAGE_READWRITE, &old)) std::abort();
        std::memcpy(p, &value, sizeof(T)); VirtualProtect(p, sizeof(T), old, &ignored);
    }
    std::string Check() { return Validation::Validate(layout, base, layout.sites, InspectFixture); }
    bool OriginalSlots() {
        for (const auto& s : layout.sites) if (*reinterpret_cast<std::uintptr_t*>(base+s.slot) != base+s.original) return false;
        return true;
    }
    void Load(const std::filesystem::path& file) {
        std::ifstream input(file, std::ios::binary); if (!input) std::abort();
        std::vector<char> bytes((std::istreambuf_iterator<char>(input)), {});
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes.data());
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(bytes.data()+dos->e_lfanew);
        if (nt->OptionalHeader.SizeOfImage > Reserved || nt->OptionalHeader.SizeOfHeaders > bytes.size()) std::abort();
        DWORD old{}; VirtualProtect(reinterpret_cast<void*>(base), Reserved, PAGE_READWRITE, &old);
        std::memset(reinterpret_cast<void*>(base), 0, Reserved);
        std::memcpy(reinterpret_cast<void*>(base), bytes.data(), nt->OptionalHeader.SizeOfHeaders);
        const auto* sections = IMAGE_FIRST_SECTION(nt);
        for (unsigned i=0; i<nt->FileHeader.NumberOfSections; ++i) {
            const auto& s=sections[i]; const auto count=(std::min)(s.SizeOfRawData,s.Misc.VirtualSize);
            if (s.PointerToRawData+std::uint64_t(count)>bytes.size() || s.VirtualAddress+std::uint64_t(count)>Reserved) std::abort();
            std::memcpy(reinterpret_cast<void*>(base+s.VirtualAddress),bytes.data()+s.PointerToRawData,count);
        }
        const auto reloc=Nt().OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        const auto delta=base-nt->OptionalHeader.ImageBase;
        for (std::uint32_t pos=0;pos<reloc.Size;) {
            const auto* block=reinterpret_cast<const IMAGE_BASE_RELOCATION*>(base+reloc.VirtualAddress+pos);
            if (block->SizeOfBlock<8 || block->SizeOfBlock>reloc.Size-pos) std::abort();
            const auto* entries=reinterpret_cast<const WORD*>(block+1);
            for (unsigned i=0;i<(block->SizeOfBlock-8)/2;++i)
                if (entries[i]>>12==IMAGE_REL_BASED_DIR64) *reinterpret_cast<std::uintptr_t*>(base+block->VirtualAddress+(entries[i]&0xfff))+=delta;
            pos+=block->SizeOfBlock;
        }
        ProtectSections();
    }
};
int main(int argc,char** argv) {
    unsigned errors{};
    const auto check=[&](bool ok,const char* message) {std::printf("%s %s\n",ok?"PASS":"FAIL",message);errors+=!ok;};
    Fixture f;
    check(f.Check().empty(),"known camera layout validates at a relocated image base");
    f.Nt().OptionalHeader.Subsystem=IMAGE_SUBSYSTEM_WINDOWS_CUI;
    f.Nt().FileHeader.TimeDateStamp=0x12345678;
    f.Nt().OptionalHeader.CheckSum=0x76543210;
    f.Nt().OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG]={0x3100000,28};
    check(f.Check().empty(),"different subsystem, timestamp, checksum and debug metadata remain compatible");
    f.Nt().FileHeader.NumberOfSections=3;f.Nt().OptionalHeader.SizeOfImage=0x3400000;
    f.Sections()[2].VirtualAddress=0x3300000;f.Sections()[2].Misc.VirtualSize=0x1000;
    f.Sections()[2].Characteristics=IMAGE_SCN_MEM_READ|IMAGE_SCN_MEM_WRITE;
    check(f.Check().empty(),"additional converter startup section does not invalidate unchanged camera layout");
    f.Nt().FileHeader.NumberOfSections=2;f.Nt().OptionalHeader.SizeOfImage=0x3200000;
    for(const auto& s:Validation::Signatures) {
        const unsigned char changed=s.bytes[20]^1; f.Write(s.rva+20,changed);
        const auto error=f.Check();
        check(error.find("signature mismatch")!=std::string::npos && error.find(s.name)!=std::string::npos,"non-prologue change in every required function is rejected with its name");
        f.Write(s.rva+20,s.bytes[20]);
    }
    for(const auto& s:Validation::HookSites) {
        f.Write(s.slot,f.base+s.original+1); const auto error=f.Check();
        check(error.find("hook conflict")!=std::string::npos && error.find("expected")!=std::string::npos,"every one of eight conflicting slots is rejected with target detail");
        f.Write(s.slot,f.base+s.original);
    }
    check(!Validation::Validate(f.base,std::span(Validation::HookSites).first(7),InspectFixture).empty(),"incomplete hook plan rejected");
    auto plan=Validation::HookSites;plan[7]=plan[6];
    check(!Validation::Validate(f.base,plan,InspectFixture).empty(),"unexpected or duplicate hook layout rejected");
    auto& nt=f.Nt();const auto machine=nt.FileHeader.Machine;nt.FileHeader.Machine=IMAGE_FILE_MACHINE_I386;
    check(!f.Check().empty(),"wrong architecture rejected");nt.FileHeader.Machine=machine;
    const auto magic=nt.OptionalHeader.Magic;nt.OptionalHeader.Magic=IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    check(!f.Check().empty(),"32-bit optional header rejected");nt.OptionalHeader.Magic=magic;
    const auto header_size=nt.OptionalHeader.SizeOfHeaders;nt.OptionalHeader.SizeOfHeaders=0x80;
    check(!f.Check().empty(),"section table outside headers rejected");nt.OptionalHeader.SizeOfHeaders=header_size;
    const auto size=nt.OptionalHeader.SizeOfImage;nt.OptionalHeader.SizeOfImage=0x1000;
    check(!f.Check().empty(),"truncated image rejected");nt.OptionalHeader.SizeOfImage=size;
    const auto sections=nt.FileHeader.NumberOfSections;nt.FileHeader.NumberOfSections=97;
    check(!f.Check().empty(),"excessive section count rejected");nt.FileHeader.NumberOfSections=sections;
    const auto flags=f.Sections()[0].Characteristics;f.Sections()[0].Characteristics=IMAGE_SCN_MEM_READ;
    check(!f.Check().empty(),"non-executable function section rejected");f.Sections()[0].Characteristics=flags|IMAGE_SCN_MEM_WRITE;
    check(!f.Check().empty(),"writable code section rejected");f.Sections()[0].Characteristics=flags;
    const auto data_flags=f.Sections()[1].Characteristics;f.Sections()[1].Characteristics|=IMAGE_SCN_MEM_EXECUTE;
    check(!f.Check().empty(),"executable data/hook section rejected");f.Sections()[1].Characteristics=data_flags;
    const auto data=f.Sections()[1].VirtualAddress;f.Sections()[1].VirtualAddress=0x10000;
    check(!f.Check().empty(),"overlapping sections rejected");f.Sections()[1].VirtualAddress=data;
    DWORD old{},ignored{};auto* code=reinterpret_cast<void*>(f.base+Validation::Signatures[0].rva);
    VirtualProtect(code,64,PAGE_NOACCESS,&old);check(!f.Check().empty(),"unreadable code page rejected without access violation");VirtualProtect(code,64,old,&ignored);
    VirtualProtect(code,64,PAGE_READONLY,&old);check(!f.Check().empty(),"non-executable function memory rejected");VirtualProtect(code,64,old,&ignored);
    VirtualProtect(code,64,PAGE_READONLY|PAGE_GUARD,&old);check(!f.Check().empty(),"guarded code page rejected without consuming guard");VirtualProtect(code,64,old,&ignored);
    auto* last=reinterpret_cast<void*>(f.base+Validation::HookSites[7].slot);
    VirtualProtect(last,8,PAGE_NOACCESS,&old);check(!f.Check().empty(),"unreadable final hook page rejected");VirtualProtect(last,8,old,&ignored);
    const auto self=reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    check(Validation::InspectImage(self,self,sizeof(IMAGE_DOS_HEADER),false),"production inspector accepts mapped module headers");
    check(!Validation::InspectImage(f.base,f.base,64,false),"production inspector rejects private allocations pretending to be a module");
    check(!Validation::InspectImage(self,f.base,64,false),"production inspector rejects a different allocation");
    check(!Validation::Validate(0,Validation::HookSites).empty(),"null image rejected");
    image=f.base;
    std::vector<std::string> messages;
    const Validation::Report report=[&](const std::string& message) { messages.push_back(message); };
    f.Write(Validation::HookSites[7].slot,std::uintptr_t{});protect_calls=exchange_calls=0;
    check(!InstallCameraHooks(InspectFixture,report) && protect_calls==0 && exchange_calls==0,"invalid last slot prevents every hook write");
    check(messages.back().starts_with("VALIDATION FAILED:") && std::none_of(messages.begin(),messages.end(),[](const auto& s){return s.starts_with("HOOK INSTALLED");}),"failure log confirms no hooks installed");
    f.Write(Validation::HookSites[7].slot,f.base+Validation::HookSites[7].original);
    protect_calls=exchange_calls=0;fail_protect=5;
    check(!InstallCameraHooks(InspectFixture) && f.OriginalSlots() && status.find("rolled back")!=std::string::npos,"partial installation protection failure rolls back previous slots");
    fail_protect=0;protect_calls=exchange_calls=0;race_exchange=5;
    check(!InstallCameraHooks(InspectFixture) && status.find("changed during installation")!=std::string::npos,"concurrent hook ownership change is detected");
    bool preserved=true;
    for(unsigned i=0;i<Validation::HookSites.size();++i) {
        const auto& s=Validation::HookSites[i];const auto value=*reinterpret_cast<std::uintptr_t*>(f.base+s.slot);
        preserved &= value==f.base+s.original+(i==4?16:0);
        f.Write(s.slot,f.base+s.original);
    }
    check(preserved,"rollback preserves third-party slot while restoring our earlier writes");
    race_exchange=0;protect_calls=exchange_calls=0;
    fail_protect=4;
    check(!InstallCameraHooks(InspectFixture) && f.OriginalSlots() && status.find("restore camera hook protection")!=std::string::npos,"protection-restoration failure also rolls back the just-installed slot");
    fail_protect=0;protect_calls=exchange_calls=0;
    messages.clear();
    check(InstallCameraHooks(InspectFixture,report) && exchange_calls==8,"all eight hooks install only after full validation");
    check(std::count_if(messages.begin(),messages.end(),[](const auto& s){return s.starts_with("HOOK VALIDATED");})==8,"log contains all eight successful slot validations");
    check(std::count_if(messages.begin(),messages.end(),[](const auto& s){return s.starts_with("HOOK INSTALLED");})==8 && messages.back().starts_with("INSTALLATION SUCCESS:"),"log contains eight installed hooks and final success confirmation");
    // FEAT-GT7-259: GT7's driving cameras take one hook, validated and installed the same way.
    Fixture g(Gt7::Layout,Gt7Shape);
    check(g.Check().empty(),"GT7's onboard camera layout validates at a relocated image base");
    check(!Validation::Validate(Gt7::Layout,f.base,Gt7::Sites,InspectFixture).empty() &&
          !Validation::Validate(g.base,Validation::HookSites,InspectFixture).empty(),"neither game's executable validates as the other's");
    {
        const auto& s=Gt7::Signatures[0];const unsigned char changed=s.bytes[40]^1;g.Write(s.rva+40,changed);
        const auto error=g.Check();
        check(error.find("signature mismatch")!=std::string::npos && error.find(s.name)!=std::string::npos,"a changed GT7 onboard update is rejected with its name");
        g.Write(s.rva+40,s.bytes[40]);
    }
    const auto& site=Gt7::Sites[0];
    g.Write(site.slot,g.base+site.original+1);
    check(g.Check().find("hook conflict")!=std::string::npos,"a GT7 onboard slot taken by another hook is rejected");
    g.Write(site.slot,g.base+site.original);
    image=g.base;messages.clear();protect_calls=exchange_calls=0;fail_protect=1;
    check(!Gt7::InstallHooks(InspectFixture,report) && g.OriginalSlots() && status.find("writable")!=std::string::npos,"GT7 hook left as the game's when its slot cannot be written");
    fail_protect=0;protect_calls=exchange_calls=0;messages.clear();
    const auto slot_value=[&]{return *reinterpret_cast<std::uintptr_t*>(g.base+site.slot);};
    check(Gt7::InstallHooks(InspectFixture,report) && exchange_calls==1 && slot_value()==reinterpret_cast<std::uintptr_t>(&Gt7::OnboardView) &&
          reinterpret_cast<std::uintptr_t>(Gt7::original)==g.base+site.original,"GT7's onboard hook installs after validation and keeps the game's update");
    check(std::count(messages.begin(),messages.end(),"INSTALLATION SUCCESS: all 1/1 camera hooks installed.")==1 &&
          std::count_if(messages.begin(),messages.end(),[](const auto& s){return s.starts_with("HOOK VALIDATED 1/1");})==1,"GT7 log counts its one hook");
    exchange_calls=0;
    check(!Gt7::InstallHooks(InspectFixture) && exchange_calls==0 && slot_value()==reinterpret_cast<std::uintptr_t>(&Gt7::OnboardView),"a second GT7 installation finds the hook in place and writes nothing");
    // FIX-GT7-314: 1.73 takes its own addresses, and a version neither knows is reported as before.
    {
        Fixture h(Gt7::Layout173,Gt7Shape173);
        check(h.Check().empty() && &Gt7::LayoutOf(h.base,InspectFixture)==&Gt7::Layout173 &&
              &Gt7::LayoutOf(g.base,InspectFixture)==&Gt7::Layout,"each GT7 version is recognised by its onboard update");
        const auto& site173=Gt7::Sites173[0];image=h.base;exchange_calls=0;
        check(Gt7::InstallHooks(InspectFixture) && exchange_calls==1 &&
              *reinterpret_cast<std::uintptr_t*>(h.base+site173.slot)==reinterpret_cast<std::uintptr_t>(&Gt7::OnboardView) &&
              reinterpret_cast<std::uintptr_t>(Gt7::original)==h.base+site173.original,"GT7 1.73's onboard hook installs and keeps the game's update");
        const auto& s=Gt7::Signatures173[0];const unsigned char changed=s.bytes[40]^1;h.Write(s.rva+40,changed);
        exchange_calls=0;
        check(!Gt7::InstallHooks(InspectFixture) && exchange_calls==0 && status.find("mismatch")!=std::string::npos,"an unknown GT7 version is left alone");
        image=g.base;
    }
    // Real images: a converted GT Sport (or - to skip it), then a converted GT7.
    if(argc>=2 && std::string_view(argv[1])!="-") {
        Fixture actual;actual.Load(std::filesystem::path(argv[1]));
        const auto error=actual.Check();if(!error.empty())std::printf("REAL IMAGE: %s\n",error.c_str());
        check(error.empty(),"real converted GT Sport image validates after PE relocation");
        actual.Nt().OptionalHeader.Subsystem=IMAGE_SUBSYSTEM_WINDOWS_CUI;
        actual.Nt().FileHeader.TimeDateStamp^=1;
        check(actual.Check().empty(),"real image remains compatible after unrelated PE metadata changes");
    }
    if(argc>=3) {
        Fixture actual(Gt7::Layout,Gt7Shape);actual.Load(std::filesystem::path(argv[2]));
        const auto& layout=Gt7::LayoutOf(actual.base,InspectFixture);
        const auto error=Validation::Validate(layout,actual.base,layout.sites,InspectFixture);
        if(!error.empty())std::printf("REAL GT7 IMAGE: %s\n",error.c_str());
        check(error.empty(),"real converted GT7 image validates after PE relocation");
    }
    std::printf("Validation failures: %u\n",errors);return errors?1:0;
}
