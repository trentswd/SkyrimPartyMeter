// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
// Included in Plugin.cpp. Never load another executable or change its headers.
bool VerifyAlternateLayout(const RuntimeAudit& audit, std::uintptr_t base, const IMAGE_NT_HEADERS64& pe, bool probe)
{
    const auto& header = pe.OptionalHeader;
    if (pe.FileHeader.TimeDateStamp != audit.timestamp) return false;
    const auto count = pe.FileHeader.NumberOfSections;
    if (pe.Signature != IMAGE_NT_SIGNATURE || pe.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        pe.FileHeader.SizeOfOptionalHeader != sizeof(header) || header.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        header.SectionAlignment != 4096 || !count || count > 96) return false;
    const auto table = reinterpret_cast<std::uintptr_t>(&pe) + sizeof(pe);
    if (!ImagePage(table,base,count*sizeof(IMAGE_SECTION_HEADER),readablePage)) return false;

    layout::Image view{pe.FileHeader.TimeDateStamp,header.SizeOfImage};
    auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(table);
    for (unsigned i=0; i<count; ++i) {
        const auto& s = sections[i];
        const auto name = std::string_view(reinterpret_cast<const char*>(s.Name),sizeof(s.Name));
        const auto label = name.substr(0,name.find('\0'));
        const layout::Section section{s.VirtualAddress,s.Misc.VirtualSize};
        if (section.start > view.size || section.length > view.size-section.start) return false;
        // The renderer has a second, smaller .text section.
        if (label == ".text" && !view.code.start) view.code = section;
        else if (label == ".rdata") view.constants = section;
        else if (label == ".data") view.data = section;
        else if (label == ".pdata") view.unwind = section;
        else if (label == ".reloc") view.reloc = section;
    }
    SKSE::log::info("[compat-layout] code={:#x}+{:#x} rdata={:#x}+{:#x} data={:#x}+{:#x} pdata={:#x}+{:#x} reloc={:#x}+{:#x}",
        view.code.start,view.code.length,view.constants.start,view.constants.length,view.data.start,view.data.length,
        view.unwind.start,view.unwind.length,view.reloc.start,view.reloc.length);
    if (probe) {
        // Rehearse only the metadata decision. The executable is never modified.
        const auto end = view.reloc.start + view.reloc.length;
        view.size = (end + 4095u) & ~4095u;
    }
    const auto* profile = layout::Alternative(audit.timestamp,audit.imageSize,view);
    if (!profile) return false;
    static_assert(captureSeatCount == std::size(layout::tables));
    try {
        // Missing forward IDs can terminate the process in CommonLib.
        // Use its iterable mapping only on the alternate path or explicit probe.
        const REL::Offset2ID mapping;
        const auto lookup = [&](unsigned id,std::uintptr_t expected) -> std::uintptr_t {
            const auto it = std::find_if(mapping.begin(),mapping.end(),[id](const auto& row){ return row.id == id; });
            const auto found = it == mapping.end() ? 0u : it->offset;
            if (found != expected)
                SKSE::log::warn("[compat-layout] id={} expected={:#x} found={:#x}",id,expected,found);
            return found;
        };
        const auto extent = [&](std::uintptr_t offset) -> unsigned {
            DWORD64 owner{};
            const auto* fn = RtlLookupFunctionEntry(base+offset,&owner,nullptr);
            if (!fn || owner != base || fn->BeginAddress != offset || fn->EndAddress <= offset ||
                fn->EndAddress > view.code.start + view.code.length ||
                !ImagePage(base+offset,base,1,executablePage)) return 0;
            return fn->EndAddress - fn->BeginAddress;
        };
        const auto result = layout::Verify(*profile,audit,lookup,extent);
        if (!result) {
            SKSE::log::warn("[compat-layout] rejected reason={} index={}",result.reason,result.index);
            return false;
        }
    } catch (const std::exception&) {
        SKSE::log::warn("[compat-layout] address lookup unavailable");
        return false;
    }
    if (!probe) SKSE::log::info("[compat-layout] alternate verified, checking individual callbacks");
    return true;
}

bool CompatibleImage(const RuntimeAudit& audit, std::uintptr_t base, const IMAGE_NT_HEADERS64& pe)
{
    if (pe.FileHeader.TimeDateStamp != audit.timestamp) return false;
    if (pe.OptionalHeader.SizeOfImage != audit.imageSize)
        return VerifyAlternateLayout(audit,base,pe,false);
    // The standard path and its per-site checks stay independent of this diagnostic.
    if (fieldProbeEnabled) {
        for (const auto& profile : layout::profiles) {
            if (audit.timestamp != profile.core.timestamp || audit.imageSize != profile.fullSize) continue;
            const bool matched = VerifyAlternateLayout(audit,base,pe,true);
            SKSE::log::info("[compat-layout] probe=true simulated_size={:#x} verified={} route=standard",
                profile.core.size,matched);
            break;
        }
    }
    return true;
}
