# AMD's signed FSR DLLs (FSR 3.1 and 4.1 upscaling, src/rhi/fsr.cpp), beside vcs.exe. Loaded at run time: without them the
# game runs and only those two upscalers are missing, so a failed download is a warning. tools/deps.py reads the pins here;
# -DVCS_FSR_DLL_DIR=<folder> uses a bundled copy (a release's deps/fidelityfx), no download. Linux takes only the Vulkan
# upscaler, which the game loads itself (src/rhi/pe_loader.cpp).
set(FIDELITYFX_TAG "v2.4.0")
set(FIDELITYFX_URL "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${FIDELITYFX_TAG}/Kits/FidelityFX/signedbin")
set(FIDELITYFX_DLLS
    "amd_fidelityfx_loader_vk.dll=38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9"
    "amd_fidelityfx_upscaler_vk.dll=4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"
    "amd_fidelityfx_loader_dx12.dll=e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb"
    "amd_fidelityfx_upscaler_dx12.dll=aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace"
)

function(vcs_stage_fsr target)
    set(dir "${CMAKE_BINARY_DIR}/ThirdParty/fidelityfx")
    set(ready "")
    set(pins ${FIDELITYFX_DLLS})
    if(NOT WIN32)
        list(FILTER pins INCLUDE REGEX "upscaler_vk")
    endif()
    foreach(pin IN LISTS pins)
        string(REPLACE "=" ";" pin "${pin}")
        list(GET pin 0 name)
        list(GET pin 1 sha)
        set(out "${dir}/${name}")
        set(have "")
        if(EXISTS "${out}")
            file(SHA256 "${out}" have)
        endif()
        if(NOT have STREQUAL sha)
            if(VCS_FSR_DLL_DIR)
                file(COPY "${VCS_FSR_DLL_DIR}/${name}" DESTINATION "${dir}")
            else()
                message(STATUS "Downloading ${name} (AMD FSR SDK ${FIDELITYFX_TAG})")
                file(DOWNLOAD "${FIDELITYFX_URL}/${name}" "${out}" INACTIVITY_TIMEOUT 60 STATUS status)
            endif()
            set(have "")
            if(EXISTS "${out}")
                file(SHA256 "${out}" have)
            endif()
        endif()
        if(have STREQUAL sha)
            list(APPEND ready "${out}")
        else()
            file(REMOVE "${out}")
            message(WARNING "${name} could not be downloaded or is not the pinned file: FSR 3.1 / 4.1 will be unavailable")
        endif()
    endforeach()
    if(ready)
        # (a target of its own: ps2EntryRunner is made in another folder, where POST_BUILD commands would have to be)
        add_custom_target(vcs_fsr_dlls
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ready} "$<TARGET_FILE_DIR:${target}>"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/LICENSE.txt"
                    "$<TARGET_FILE_DIR:${target}>/amd_fidelityfx_LICENSE.txt"
            VERBATIM)
        add_dependencies(${target} vcs_fsr_dlls)
    endif()
endfunction()
