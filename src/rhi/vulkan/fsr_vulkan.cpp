#include "rhi/vulkan/fsr_vulkan.h"

#ifdef RHI_HAVE_PE_LOADER

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <drm/amdgpu_drm.h>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace rhi::fsrvk
{
    namespace
    {
        // an allocator from the DLL is Windows code the driver would call the host's way: the driver's own is used instead,
        // for each create and its destroy alike
        template <class T>
        T pass(T v)
        {
            return v;
        }
        const VkAllocationCallbacks *pass(const VkAllocationCallbacks *) { return nullptr; }

        // `Function`: volk's pointer, read at each call (a new device has new ones)
        template <auto *Function, class T = std::remove_pointer_t<decltype(Function)>>
        struct Wrap;
        template <auto *Function, class R, class... A>
        struct Wrap<Function, R (*)(A...)>
        {
            static RHI_MS_ABI R call(A... a) { return (*Function)(pass(a)...); }
        };

        // The DLL takes the first host-visible, coherent memory type for the constants it writes each frame. RADV lists
        // system memory before the card's own (resizable BAR), and reads of it across the bus have hung a card in PengVIn's
        // tests. Where the card's own memory has the same properties, the system type is shown without them: the DLL's
        // search then finds the other. Order and indices stay.
        RHI_MS_ABI void memoryProperties(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties *out)
        {
            vkGetPhysicalDeviceMemoryProperties(device, out);
            constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            constexpr VkMemoryPropertyFlags looked = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            bool twin = false;
            for (uint32_t i = 0; i < out->memoryTypeCount; ++i)
                twin |= (out->memoryTypes[i].propertyFlags & looked) == (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | host);
            for (uint32_t i = 0; twin && i < out->memoryTypeCount; ++i)
                if ((out->memoryTypes[i].propertyFlags & looked) == host)
                    out->memoryTypes[i].propertyFlags &= ~host;
        }

        // The DLL reserves 4,096,000 descriptors of each kind for its 8,000 sets, which RADV allocates for real: 32 a set
        RHI_MS_ABI VkResult descriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo *info, const VkAllocationCallbacks *,
                                           VkDescriptorPool *pool)
        {
            VkDescriptorPoolCreateInfo ci = *info;
            std::vector<VkDescriptorPoolSize> sizes(ci.pPoolSizes, ci.pPoolSizes + ci.poolSizeCount);
            for (VkDescriptorPoolSize &s : sizes)
                if (ci.maxSets == 8000u && s.descriptorCount == 4096000u)
                    s.descriptorCount = ci.maxSets * 32u;
            ci.pPoolSizes = sizes.data();
            return vkCreateDescriptorPool(device, &ci, nullptr, pool);
        }

        // Which of FSR 4.1's networks a card runs is the card's family's: float 8 on RDNA 4 (it asks Vulkan for that), 8-bit
        // integers on RDNA 3 and 2. The DLL reads the family from Windows' display driver: it takes the card's LUID from
        // Vulkan, which has one only on Windows, then asks gdi32.dll's D3DKMTQueryAdapterInfo for the driver's private data.
        // Here the LUID is made up and the family comes from the amdgpu kernel driver.
        VkPhysicalDevice g_asked = VK_NULL_HANDLE; // the card of the last LUID question, which comes right before the family's

        RHI_MS_ABI void properties2(VkPhysicalDevice device, VkPhysicalDeviceProperties2 *out)
        {
            vkGetPhysicalDeviceProperties2(device, out);
            for (auto *s = static_cast<VkBaseOutStructure *>(out->pNext); s; s = s->pNext)
            {
                if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES)
                    continue;
                auto *id = reinterpret_cast<VkPhysicalDeviceIDProperties *>(s);
                g_asked = device;
                if (id->deviceLUIDValid)
                    continue;
                for (size_t i = 0; i < VK_LUID_SIZE; ++i)
                    id->deviceLUID[i] = id->deviceUUID[i] ^ id->deviceUUID[i + VK_LUID_SIZE];
                id->deviceNodeMask = 1;
                id->deviceLUIDValid = VK_TRUE;
            }
        }

        // the family (AMDGPU_FAMILY_*) and the chip's revision in it
        bool chip(VkPhysicalDevice device, uint32_t &family, uint32_t &revision)
        {
            uint32_t count = 0;
            if (!device || vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr) != VK_SUCCESS)
                return false;
            std::vector<VkExtensionProperties> extensions(count);
            vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
            bool drm = false;
            for (const VkExtensionProperties &e : extensions)
                drm |= std::strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0;
            if (!drm)
                return false;
            VkPhysicalDeviceDrmPropertiesEXT node{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &node};
            vkGetPhysicalDeviceProperties2(device, &props);
            if (!node.hasRender || props.properties.vendorID != 0x1002u)
                return false;
            const int fd = open(("/dev/dri/renderD" + std::to_string(node.renderMinor)).c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0)
                return false;
            drm_amdgpu_info_device info{};
            drm_amdgpu_info ask{};
            ask.return_pointer = reinterpret_cast<uintptr_t>(&info);
            ask.return_size = sizeof info;
            ask.query = AMDGPU_INFO_DEV_INFO;
            const bool ok = ioctl(fd, DRM_IOCTL_AMDGPU_INFO, &ask) == 0; // the kernel copies as much as it knows
            close(fd);
            family = info.family;
            revision = info.external_rev;
            return ok && family;
        }

        struct Adapters // D3DKMT_ENUMADAPTERS
        {
            uint32_t count;
            struct
            {
                uint32_t handle, luid[2], sources;
                int32_t moves;
            } adapter[16];
        };
        static_assert(sizeof(Adapters) == 0x144);
        struct AdapterQuery // D3DKMT_QUERYADAPTERINFO
        {
            uint32_t handle, type;
            uint8_t *data;
            uint32_t size;
        };
        RHI_MS_ABI int32_t enumAdapters(Adapters *out)
        {
            uint32_t family, revision;
            *out = {};
            if (chip(g_asked, family, revision))
            {
                out->count = 1;
                out->adapter[0].handle = out->adapter[0].sources = 1;
            }
            return 0;
        }
        RHI_MS_ABI int32_t queryAdapter(const AdapterQuery *query)
        {
            constexpr uint32_t kFamily = 0x30, kRevision = 0x34; // in the driver's private data (type 0)
            uint32_t family, revision;
            if (query->handle != 1 || query->type != 0 || !query->data || query->size < kRevision + 4 || !chip(g_asked, family, revision))
                return static_cast<int32_t>(0xC000000Du); // STATUS_INVALID_PARAMETER
            std::memset(query->data, 0, query->size);
            std::memcpy(query->data + kFamily, &family, 4);
            std::memcpy(query->data + kRevision, &revision, 4);
            return 0;
        }

        RHI_MS_ABI PFN_vkVoidFunction procAddr(VkDevice, const char *name);

        struct Entry
        {
            const char *name;
            void *wrapper;
            bool (*present)();
        };
#define VK(name) {#name, reinterpret_cast<void *>(&Wrap<&::name>::call), [] { return ::name != nullptr; }}
#define OWN(name, function) {#name, reinterpret_cast<void *>(&function), [] { return ::name != nullptr; }}
        // every Vulkan name in amd_fidelityfx_upscaler_vk.dll 2.4.0
        const Entry kEntries[] = {
            OWN(vkGetDeviceProcAddr, procAddr), OWN(vkGetPhysicalDeviceMemoryProperties, memoryProperties),
            OWN(vkCreateDescriptorPool, descriptorPool), OWN(vkGetPhysicalDeviceProperties2, properties2), VK(vkAllocateDescriptorSets), VK(vkAllocateMemory), VK(vkBindBufferMemory),
            VK(vkBindImageMemory), VK(vkCmdBeginDebugUtilsLabelEXT), VK(vkCmdBindDescriptorSets), VK(vkCmdBindPipeline),
            VK(vkCmdClearColorImage), VK(vkCmdCopyBuffer), VK(vkCmdCopyBufferToImage), VK(vkCmdCopyImage), VK(vkCmdDispatch),
            VK(vkCmdDispatchIndirect), VK(vkCmdEndDebugUtilsLabelEXT), VK(vkCmdFillBuffer), VK(vkCmdPipelineBarrier),
            VK(vkCmdWriteBufferMarker2AMD), VK(vkCmdWriteBufferMarkerAMD), VK(vkCreateBuffer), VK(vkCreateBufferView),
            VK(vkCreateComputePipelines), VK(vkCreateDescriptorSetLayout), VK(vkCreateImage), VK(vkCreateImageView),
            VK(vkCreatePipelineLayout), VK(vkCreateSampler), VK(vkCreateShaderModule), VK(vkDestroyBuffer), VK(vkDestroyBufferView),
            VK(vkDestroyDescriptorPool), VK(vkDestroyDescriptorSetLayout), VK(vkDestroyImage), VK(vkDestroyImageView),
            VK(vkDestroyPipeline), VK(vkDestroyPipelineLayout), VK(vkDestroySampler), VK(vkDestroyShaderModule),
            VK(vkEnumerateDeviceExtensionProperties), VK(vkFlushMappedMemoryRanges), VK(vkFreeDescriptorSets), VK(vkFreeMemory),
            VK(vkGetBufferMemoryRequirements), VK(vkGetBufferMemoryRequirements2KHR), VK(vkGetImageMemoryRequirements),
            VK(vkGetPhysicalDeviceFeatures2), VK(vkGetPhysicalDeviceProperties), VK(vkMapMemory),
            VK(vkSetDebugUtilsObjectNameEXT), VK(vkUnmapMemory), VK(vkUpdateDescriptorSets),
            // gdi32.dll's
            {"D3DKMTEnumAdapters", reinterpret_cast<void *>(&enumAdapters), [] { return true; }},
            {"D3DKMTQueryAdapterInfo", reinterpret_cast<void *>(&queryAdapter), [] { return true; }},
        };
#undef VK
#undef OWN

        RHI_MS_ABI PFN_vkVoidFunction procAddr(VkDevice, const char *name)
        {
            return reinterpret_cast<PFN_vkVoidFunction>(import(name));
        }
    }

    void *import(const char *name)
    {
        for (const Entry &e : kEntries)
            if (std::strcmp(e.name, name) == 0)
                return e.present() ? e.wrapper : nullptr;
        if (std::getenv("PS2X_FSR_DEBUG"))
            std::fprintf(stderr, "[fsr] no wrapper for %s\n", name);
        return nullptr;
    }

    PFN_vkGetDeviceProcAddr deviceProcAddr() { return reinterpret_cast<PFN_vkGetDeviceProcAddr>(&procAddr); }
}
#endif
