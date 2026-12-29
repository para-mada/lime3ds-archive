# Optional diagnostic extension for the bundled Dynarmic 57b13858 baseline.
# Patch a build-local source copy; never mutate the git submodule or mix its ABI
# with a system Dynarmic. Normal builds retain the original dependency unchanged.
function(madalime_prepare_dynarmic_trace output_variable)
    set(source "${PROJECT_SOURCE_DIR}/externals/dynarmic")
    set(files
        "src/dynarmic/interface/A32/config.h"
        "src/dynarmic/backend/x64/a32_emit_x64.h"
        "src/dynarmic/backend/x64/a32_emit_x64_memory.cpp")
    set(hashes
        "a3b54e06be8f22f13271d47fb5e49d1573f6236f08080d18dbdcb1f0ea01c658"
        "4af1ff4fc386006e764572d4f1b1609a8a7cd8ad32bfed88d9b60800e4e2b68e"
        "f81286ac2eceda8da8b3d8b3b2ebbfb8456f8ce67b240d81c89536b13de4baa5")
    foreach(index RANGE 0 2)
        list(GET files ${index} relative)
        list(GET hashes ${index} expected)
        file(READ "${source}/${relative}" original)
        string(REPLACE "\r\n" "\n" original "${original}")
        string(SHA256 actual "${original}")
        if(NOT actual STREQUAL expected)
            message(FATAL_ERROR "Diagnostic Dynarmic baseline mismatch: ${relative}. Disable MADALIME_PRECISE_CPU_TRACE or review the extension for this revision.")
        endif()
        set(original_${index} "${original}")
    endforeach()
    file(SHA256 "${CMAKE_CURRENT_FUNCTION_LIST_FILE}" patch_hash)
    string(SUBSTRING "${patch_hash}" 0 12 patch_id)
    set(destination "${CMAKE_CURRENT_BINARY_DIR}/dynarmic-trace-${patch_id}")
    if(NOT EXISTS "${destination}/.madalime-trace-ready")
        file(COPY "${source}/" DESTINATION "${destination}" PATTERN ".git" EXCLUDE)
        set(callbacks [=[
    // MadaLime diagnostic A32/x64 direct-callback writes only. All-null by default.
    struct WriteLocationCallbacks {
        void* context = nullptr;
        void (*write8)(void*, VAddr, std::uint8_t, std::uint64_t) = nullptr;
        void (*write16)(void*, VAddr, std::uint16_t, std::uint64_t) = nullptr;
        void (*write32)(void*, VAddr, std::uint32_t, std::uint64_t) = nullptr;
        void (*write64)(void*, VAddr, std::uint64_t, std::uint64_t) = nullptr;
    } write_location_callbacks;

]=])
        string(REPLACE "    // Page Table" "${callbacks}    // Page Table" patched "${original_0}")
        file(WRITE "${destination}/src/dynarmic/interface/A32/config.h" "${patched}")
        string(REPLACE "    // Terminal instruction emitters" [=[    template<typename Callback>
    void EmitMemoryWriteWithLocation(A32EmitContext& ctx, IR::Inst* inst, Callback callback);

    // Terminal instruction emitters]=] patched "${original_1}")
        file(WRITE "${destination}/src/dynarmic/backend/x64/a32_emit_x64.h" "${patched}")
        set(helper [=[
template<typename Callback>
void A32EmitX64::EmitMemoryWriteWithLocation(A32EmitContext& ctx, IR::Inst* inst, Callback callback) {
    ASSERT(!conf.page_table && !conf.fastmem_pointer);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    // Keep one hostcall and one write. The descriptor belongs to this executed store.
    ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2], args[0]);
    code.mov(code.ABI_PARAM1, reinterpret_cast<std::uintptr_t>(conf.write_location_callbacks.context));
    code.CallFunction(callback);
    if (ordered) code.mfence();
    EmitCheckMemoryAbort(ctx, inst);
}

]=])
        string(REPLACE "void A32EmitX64::EmitA32WriteMemory8" "${helper}void A32EmitX64::EmitA32WriteMemory8" patched "${original_2}")
        foreach(width IN ITEMS 8 16 32 64)
            string(REPLACE
                "    EmitMemoryWrite<${width}, &A32::UserCallbacks::MemoryWrite${width}>(ctx, inst);"
                "    if (conf.write_location_callbacks.write${width}) {\n        EmitMemoryWriteWithLocation(ctx, inst, conf.write_location_callbacks.write${width});\n    } else {\n        EmitMemoryWrite<${width}, &A32::UserCallbacks::MemoryWrite${width}>(ctx, inst);\n    }"
                patched "${patched}")
        endforeach()
        file(WRITE "${destination}/src/dynarmic/backend/x64/a32_emit_x64_memory.cpp" "${patched}")
        file(WRITE "${destination}/.madalime-trace-ready" "${patch_hash}\n")
    endif()
    set(${output_variable} "${destination}" PARENT_SCOPE)
endfunction()
