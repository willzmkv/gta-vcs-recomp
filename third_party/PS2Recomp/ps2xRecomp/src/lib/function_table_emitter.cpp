#include "ps2recomp/Emitters/function_table_emitter.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/ps2_recompiler.h"
#include "ps2recomp/recompiler_reporter.h"
#include "ps2recomp/types.h"

#include <algorithm>
#include <cstdint>
#include <fmt/format.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ps2recomp
{
    namespace
    {
        // [gta-recomp][sa] Registration part function name (`ps2RegisterFunctionsPartNN`).
        std::string partFunctionName(size_t index)
        {
            return fmt::format("ps2RegisterFunctionsPart{:02}", index);
        }
    } // namespace

    FunctionTableEmitter::FunctionTableEmitter(CodeGenerator &codeGenerator)
        : m_codeGenerator(codeGenerator)
    {
    }

    std::string FunctionTableEmitter::emit(const std::vector<Function> &functions, const std::map<uint32_t, std::string> &stubs)
    {
        FunctionRegistrationFiles files = emitFiles(functions, stubs, 1u);
        return std::move(files.main);
    }

    FunctionRegistrationFiles FunctionTableEmitter::emitFiles(const std::vector<Function> &functions,
                                                              const std::map<uint32_t, std::string> &stubs,
                                                              uint32_t splitCount)
    {
        (void)stubs;

        CodeGenerator &cg = m_codeGenerator;
        std::vector<std::pair<uint32_t, std::string>> entries;
        std::unordered_set<uint32_t> registeredAddresses;

        auto addEntry = [&](uint32_t address, const std::string &name)
        {
            if (name.empty())
            {
                return;
            }
            if ((address & 3u) != 0u)
            {
                std::ostringstream oss;
                oss << "Unaligned function table entry for " << name << " at 0x" << std::hex << address;

                if (cg.m_reporter)
                {
                    cg.m_reporter->errorAt("function-table", name, address, oss.str());
                }

                throw std::runtime_error(oss.str());
            }
            if (!registeredAddresses.insert(address).second)
            {
                return;
            }
            entries.emplace_back(address, name);
        };

        std::vector<std::pair<uint32_t, std::string>> normalFunctions;
        std::vector<std::pair<uint32_t, std::string>> stubFunctions;
        std::vector<std::pair<uint32_t, std::string>> systemCallFunctions;
        std::vector<std::pair<uint32_t, std::string>> libraryFunctions;

        for (const auto &function : functions)
        {
            if (!function.isRecompiled && !function.isStub && !function.isSkipped)
                continue;

            std::string generatedName = cg.getFunctionName(function.start);

            if (function.isSkipped)
            {
                libraryFunctions.emplace_back(function.start, generatedName);
            }
            else if (function.isStub)
            {
                const auto target = PS2Recompiler::resolveStubTarget(function.name);
                if (target == StubTarget::Syscall)
                {
                    systemCallFunctions.emplace_back(function.start, generatedName);
                }
                else
                {
                    stubFunctions.emplace_back(function.start, generatedName);
                }
            }
            else
            {
                normalFunctions.emplace_back(function.start, generatedName);
            }
        }

        if (cg.m_bootstrapInfo.valid)
        {
            std::string entryTarget = cg.m_bootstrapInfo.entryName;
            if (entryTarget.empty())
            {
                entryTarget = cg.getFunctionName(cg.m_bootstrapInfo.entry);
            }
            if (entryTarget.empty())
            {
                throw std::runtime_error("No entry function name available for registration.");
            }
            addEntry(cg.m_bootstrapInfo.entry, entryTarget);
        }

        for (const auto &[address, name] : normalFunctions)
        {
            addEntry(address, name);
        }

        for (const auto &[ownerStart, targets] : cg.m_resumeEntryTargetsByOwner)
        {
            const std::string ownerName = cg.getFunctionName(ownerStart);
            if (ownerName.empty())
            {
                continue;
            }

            for (uint32_t target : targets)
            {
                addEntry(target, ownerName);
            }
        }

        for (const auto &[address, name] : stubFunctions)
        {
            addEntry(address, name);
        }
        for (const auto &[address, name] : systemCallFunctions)
        {
            addEntry(address, name);
        }
        for (const auto &[address, name] : libraryFunctions)
        {
            addEntry(address, name);
        }

        std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b)
                  { return a.first < b.first; });

        uint32_t tableBase = 0u;
        uint32_t tableEnd = 0u;
        uint32_t slotCount = 0u;
        if (!entries.empty())
        {
            tableBase = entries.front().first & ~3u;
            tableEnd = (entries.back().first + 4u + 3u) & ~3u;
            slotCount = (tableEnd - tableBase) >> 2;
        }

        // [gta-recomp][sa] Emit single initializer when unsplit, or dispatcher + balanced Entry table parts
        // (avoids per-store optimization bottlenecks in parallel split builds and dead dual-vector allocations).
        const std::string includes =
            "#include \"ps2_runtime.h\"\n"
            "#include <ps2_recompiled_functions.h>\n"
            "#include \"ps2_stubs.h\"\n"
            "#include <ps2_recompiled_stubs.h>\n"
            "#include \"ps2_syscalls.h\"\n\n";

        FunctionRegistrationFiles files;
        std::stringstream ss;
        ss << includes;

        ss << "extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x" << std::hex << tableBase << "u;\n";
        ss << "extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x" << std::hex << tableEnd << "u;\n";
        ss << "extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = " << std::dec << slotCount << "u;\n";
        ss << "PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[" << std::dec << (slotCount == 0u ? 1u : slotCount) << "u] = {};\n\n";

        auto emitSingleInitializer = [&]()
        {
            ss << "namespace {\n";
            ss << "struct GeneratedFunctionTableInitializer {\n";
            ss << "    GeneratedFunctionTableInitializer() {\n";
            for (const auto &[address, name] : entries)
            {
                const uint32_t slot = (address - tableBase) >> 2;
                ss << "        g_ps2RecompiledFunctionTable[" << std::dec << slot << "] = " << name
                   << "; // 0x" << std::hex << address << std::dec << "\n";
            }
            ss << "    }\n";
            ss << "};\n";
            ss << "static const GeneratedFunctionTableInitializer g_generatedFunctionTableInitializer;\n";
            ss << "}\n";
            files.main = ss.str();
            return files;
        };

        if (splitCount == 1u || entries.size() <= 1u)
        {
            return emitSingleInitializer();
        }

        std::vector<std::string> dataLines;
        dataLines.reserve(entries.size());
        size_t totalBytes = 0;
        for (const auto &[address, name] : entries)
        {
            const uint32_t slot = (address - tableBase) >> 2;
            dataLines.push_back(fmt::format("    {{{}u, {}}}, // 0x{:x}\n", slot, name, address));
            totalBytes += dataLines.back().size();
        }

        size_t parts = (splitCount == 0u)
                           ? (totalBytes + kRegisterPartBytes - 1) / kRegisterPartBytes
                           : static_cast<size_t>(splitCount);
        parts = std::max<size_t>(1, std::min(parts, entries.size()));
        if (parts <= 1)
        {
            return emitSingleInitializer();
        }

        std::vector<std::pair<size_t, size_t>> ranges;
        size_t begin = 0;
        size_t accumulated = 0;
        for (size_t i = 0; i + 1 < entries.size() && ranges.size() + 1 < parts; ++i)
        {
            accumulated += dataLines[i].size();
            if (accumulated * parts >= totalBytes * (ranges.size() + 1))
            {
                ranges.emplace_back(begin, i + 1);
                begin = i + 1;
            }
        }
        if (begin < entries.size())
        {
            ranges.emplace_back(begin, entries.size());
        }

        for (size_t i = 0; i < ranges.size(); ++i)
        {
            ss << "void " << partFunctionName(i) << "();\n";
        }
        ss << "\nnamespace {\n";
        ss << "struct GeneratedFunctionTableInitializer {\n";
        ss << "    GeneratedFunctionTableInitializer() {\n";
        for (size_t i = 0; i < ranges.size(); ++i)
        {
            ss << "        " << partFunctionName(i) << "();\n";
        }
        ss << "    }\n";
        ss << "};\n";
        ss << "static const GeneratedFunctionTableInitializer g_generatedFunctionTableInitializer;\n";
        ss << "}\n";
        files.main = ss.str();

        files.parts.reserve(ranges.size());
        for (size_t i = 0; i < ranges.size(); ++i)
        {
            std::stringstream ps;
            ps << "// Part " << (i + 1) << " of " << ranges.size() << " of the function table registration (register_functions.cpp).\n";
            ps << includes;
            ps << "namespace {\n";
            ps << "struct Entry { uint32_t slot; PS2Runtime::RecompiledFunction function; };\n";
            ps << "const Entry kEntries[] = {\n";
            for (size_t k = ranges[i].first; k < ranges[i].second; ++k)
            {
                ps << dataLines[k];
            }
            ps << "};\n";
            ps << "}\n\n";
            ps << "void " << partFunctionName(i) << "() {\n";
            ps << "    for (const Entry &entry : kEntries) {\n";
            ps << "        g_ps2RecompiledFunctionTable[entry.slot] = entry.function;\n";
            ps << "    }\n";
            ps << "}\n";
            files.parts.push_back(ps.str());
        }
        return files;
    }
}
