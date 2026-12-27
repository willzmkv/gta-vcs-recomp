#ifndef PS2RECOMP_FUNCTION_TABLE_EMITTER_H
#define PS2RECOMP_FUNCTION_TABLE_EMITTER_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ps2recomp
{
    struct Function;
    class CodeGenerator;

    // [gta-recomp][sa] Registration files: main is register_functions.cpp (the table + dispatcher), parts are
    // register_functions_partNN.cpp (empty when unsplit).
    struct FunctionRegistrationFiles
    {
        std::string main;
        std::vector<std::string> parts;
    };

    // Target byte size per part when splitCount == 0 (auto).
    constexpr size_t kRegisterPartBytes = 2000000;

    class FunctionTableEmitter
    {
    public:
        explicit FunctionTableEmitter(CodeGenerator &codeGenerator);

        std::string emit(const std::vector<Function> &functions, const std::map<uint32_t, std::string> &stubs);
        // splitCount: 1 = one file, N = N parts, 0 = ~kRegisterPartBytes per part (one file when smaller).
        FunctionRegistrationFiles emitFiles(const std::vector<Function> &functions,
                                            const std::map<uint32_t, std::string> &stubs,
                                            uint32_t splitCount);

    private:
        CodeGenerator &m_codeGenerator;
    };
}

#endif // PS2RECOMP_FUNCTION_TABLE_EMITTER_H
