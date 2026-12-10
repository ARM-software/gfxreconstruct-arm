/*
** Copyright (c) 2021-2025 LunarG, Inc.
** Copyright (c) 2021-2025 Advanced Micro Devices, Inc. All rights reserved.
** Copyright (c) 2023-2025 Qualcomm Technologies, Inc. and/or its subsidiaries.
** Copyright (c) 2025 Arm Limited and/or its affiliates <open-source-office@arm.com>
**
** Permission is hereby granted, free of charge, to any person obtaining a
** copy of this software and associated documentation files (the "Software"),
** to deal in the Software without restriction, including without limitation
** the rights to use, copy, modify, merge, publish, distribute, sublicense,
** and/or sell copies of the Software, and to permit persons to whom the
** Software is furnished to do so, subject to the following conditions:
**
** The above copyright notice and this permission notice shall be included in
** all copies or substantial portions of the Software.
**
** THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
** IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
** FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
** AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
** LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
** FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
** DEALINGS IN THE SOFTWARE.
*/

#include "decode/dx12_replay_consumer_base.h"

#include "decode/dx12_enum_util.h"
#include "decode/custom_dx12_struct_object_mappers.h"
#include "generated/generated_dx12_call_id_to_string.h"
#include "graphics/dx12_shader_tool.h"
#include "generated/generated_dx12_enum_to_string.h"
#include "graphics/dx12_util.h"
#include "graphics/dx12_image_renderer.h"
#include "util/gpu_va_range.h"
#include "util/platform.h"
#include "util/file_path.h"
#include "util/image_writer.h"
#include "util/to_string.h"

#include <dxgidebug.h>

#include <cassert>

GFXRECON_BEGIN_NAMESPACE(gfxrecon)
GFXRECON_BEGIN_NAMESPACE(decode)

constexpr uint32_t kDefaultWaitTimeout = INFINITE;

constexpr uint64_t kInternalEventId = static_cast<uint64_t>(~0);

// A batch retains both CPU data and upload allocations, regardless of available system memory.
constexpr size_t kMaxResourceInitBatchSize = 256 * 1024 * 1024;

template <typename T, typename U>
void SetExtraInfo(HandlePointerDecoder<T>* decoder, std::unique_ptr<U>&& extra_info)
{
    auto object_info = static_cast<DxObjectInfo*>(decoder->GetConsumerData(0));
    assert(object_info != nullptr);

    object_info->extra_info = std::move(extra_info);
}

static void ReplayDestructionCallback(void* context)
{
    GFXRECON_UNREFERENCED_PARAMETER(context);
    GFXRECON_LOG_DEBUG("ID3DDestructionNotifier::RegisterDestructionCallback - Callback Invoked");
}

static void ReplayMessageFunc(D3D12_MESSAGE_CATEGORY category,
                              D3D12_MESSAGE_SEVERITY severity,
                              D3D12_MESSAGE_ID       id,
                              LPCSTR                 description,
                              void*                  context)
{
    GFXRECON_UNREFERENCED_PARAMETER(category);
    GFXRECON_UNREFERENCED_PARAMETER(context);

    if (description != nullptr)
    {
        constexpr auto kPrefix = "ID3D12InfoQueue1::ID3D12InfoQueue1 - Callback Invoked:";

        switch (severity)
        {
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_CORRUPTION:
                GFXRECON_LOG_DEBUG("%s D3D12 CORRUPTION: [ID %d] %s\n", kPrefix, id, description);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_ERROR:
                GFXRECON_LOG_DEBUG("%s D3D12 ERROR: [ID %d] %s\n", kPrefix, id, description);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_WARNING:
                GFXRECON_LOG_DEBUG("%s D3D12 WARNING: [ID %d] %s\n", kPrefix, id, description);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_INFO:
                GFXRECON_LOG_DEBUG("%s D3D12 INFO: [ID %d] %s\n", kPrefix, id, description);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_MESSAGE:
                GFXRECON_LOG_DEBUG("%s D3D12 MESSAGE: [ID %d] %s\n", kPrefix, id, description);
                break;
            default:
                break;
        }
    }
}

void InitialResourceExtraInfo(format::HandleId             device_id,
                              HandlePointerDecoder<void*>* resource_decoder,
                              D3D12_RESOURCE_STATES        initial_state,
                              bool                         is_reserved_resource)
{
    auto res        = static_cast<ID3D12Resource*>(*resource_decoder->GetHandlePointer());
    auto extra_info = std::make_unique<D3D12ResourceInfo>();

    extra_info->subresource_count = graphics::Dx12ResourceDataUtil::GetSubresourceCount(res);
    extra_info->resource_state_infos.resize(extra_info->subresource_count);
    for (auto& info : extra_info->resource_state_infos)
    {
        info.states        = initial_state;
        info.barrier_flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    extra_info->is_reserved_resource = is_reserved_resource;
    extra_info->parent_id            = device_id;

    SetExtraInfo(resource_decoder, std::move(extra_info));
}

Dx12ReplayConsumerBase::Dx12ReplayConsumerBase(std::shared_ptr<application::Application> application,
                                               const DxReplayOptions&                    options) :
    application_(application),
    options_(options), current_message_length_(0), info_queue_(nullptr), resource_data_util_(nullptr),
    frame_buffer_renderer_(nullptr), debug_layer_enabled_(false), set_auto_breadcrumbs_enablement_(false),
    set_breadcrumb_context_enablement_(false), set_page_fault_enablement_(false), loading_trim_state_(false),
    fps_info_(nullptr), unique_proxy_window_id_counter_(0), frame_end_marker_count_(0)
{
    assert(options_.create_resource_allocator != nullptr);

    if (options_.enable_validation_layer)
    {
        gfxrecon::graphics::dx12::ID3D12DebugComPtr dx12_debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dx12_debug))))
        {
            EnableDebugLayer(dx12_debug);
        }
        else
        {
            GFXRECON_LOG_WARNING("Failed to enable D3D12 debug layer for replay option '--validate'.");
            options_.enable_validation_layer = false;
        }
    }

    if (options_.enable_debug_device_lost)
    {
        gfxrecon::graphics::dx12::ID3D12DeviceRemovedExtendedDataSettings1ComPtr dred_settings = nullptr;

        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred_settings))))
        {
            SetAutoBreadcrumbsEnablement(dred_settings, D3D12_DRED_ENABLEMENT_FORCED_ON);
            SetBreadcrumbContextEnablement(dred_settings, D3D12_DRED_ENABLEMENT_FORCED_ON);
            SetPageFaultEnablement(dred_settings, D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
        else
        {
            GFXRECON_LOG_WARNING(
                "Failed to enable ID3D12DeviceRemovedExtendedDataSettings1 for replay option '--debug-device-lost'.");
            options_.enable_debug_device_lost = false;
        }
    }

    if (!options.screenshot_ranges.empty())
    {
        InitializeScreenshotHandler();
    }

#ifdef GFXRECON_AGS_SUPPORT
    SetAgsMarkerInjector();
#endif

    DetectAdapters();

    auto get_object_func = std::bind(&Dx12ReplayConsumerBase::GetObjectInfo, this, std::placeholders::_1);
    resource_value_mapper_ =
        std::make_unique<Dx12ResourceValueMapper>(get_object_func, shader_id_map_, gpu_va_map_, descriptor_map_);

    arm_features_ = std::make_unique<Dx12ReplayConsumerArmFeatures>(this);

    if (options_.swapchain_option == util::SwapchainOption::kVirtual)
    {
        GFXRECON_LOG_INFO("DX12 virtual swapchain mapping activates for a trimmed current back-buffer index mismatch.");
    }
}

#ifdef GFXRECON_AGS_SUPPORT
void Dx12ReplayConsumerBase::SetAgsMarkerInjector(AGSContext* ags_context)
{
    if (options_.ags_inject_markers)
    {
        ags_marker_injector_ = graphics::Dx12AgsMarkerInjector::Create();

        if (ags_marker_injector_ != nullptr)
        {
            AGSConfiguration ags_config   = {};
            AGSGPUInfo       ags_gpu_info = {};

            if (ags_context == nullptr)
            {
                AGSReturnCode ags_return =
                    agsInitialize(AGS_MAKE_VERSION(AMD_AGS_VERSION_MAJOR, AMD_AGS_VERSION_MINOR, AMD_AGS_VERSION_PATCH),
                                  &ags_config,
                                  &ags_context,
                                  &ags_gpu_info);

                if (ags_return != AGS_SUCCESS)
                {
                    GFXRECON_LOG_WARNING("Failed to initialize AGS. Marker injection disabled.");

                    options_.ags_inject_markers = false;
                    ags_marker_injector_        = nullptr;
                }
            }
            if (ags_context != nullptr)
            {
                ags_marker_injector_->SetContext(ags_context);
            }
        }
    }
}
#endif

void Dx12ReplayConsumerBase::EnableDebugLayer(ID3D12Debug* dx12_debug)
{
    if (!debug_layer_enabled_)
    {
        debug_layer_enabled_ = true;
        dx12_debug->EnableDebugLayer();
        if (FAILED(DXGIGetDebugInterface1(0, IID_PPV_ARGS(&info_queue_))))
        {
            GFXRECON_LOG_WARNING(
                "Failed to retrieve IDXGIInfoQueue for replay option '--validate' or trimming EnableDebugLayer.");
        }
        else
        {
            SetDebugMsgFilter(options_.DeniedDebugMessages, options_.AllowedDebugMessages);
        }
    }
}

void Dx12ReplayConsumerBase::OverrideSetAutoBreadcrumbsEnablement(DxObjectInfo*         replay_object_info,
                                                                  D3D12_DRED_ENABLEMENT enablement)
{
    auto replay_object = static_cast<ID3D12DeviceRemovedExtendedDataSettings1*>(replay_object_info->object);
    SetAutoBreadcrumbsEnablement(replay_object, enablement);
}

void Dx12ReplayConsumerBase::SetAutoBreadcrumbsEnablement(ID3D12DeviceRemovedExtendedDataSettings1* dred_settings,
                                                          D3D12_DRED_ENABLEMENT                     enablement)
{
    if (!set_auto_breadcrumbs_enablement_)
    {
        set_auto_breadcrumbs_enablement_ = true;
        dred_settings->SetAutoBreadcrumbsEnablement(enablement);
    }
}

void Dx12ReplayConsumerBase::OverrideSetBreadcrumbContextEnablement(DxObjectInfo*         replay_object_info,
                                                                    D3D12_DRED_ENABLEMENT enablement)
{
    auto replay_object = static_cast<ID3D12DeviceRemovedExtendedDataSettings1*>(replay_object_info->object);
    SetBreadcrumbContextEnablement(replay_object, enablement);
}

void Dx12ReplayConsumerBase::SetBreadcrumbContextEnablement(ID3D12DeviceRemovedExtendedDataSettings1* dred_settings,
                                                            D3D12_DRED_ENABLEMENT                     enablement)
{
    if (!set_breadcrumb_context_enablement_)
    {
        set_breadcrumb_context_enablement_ = true;
        dred_settings->SetBreadcrumbContextEnablement(enablement);
    }
}

void Dx12ReplayConsumerBase::OverrideSetPageFaultEnablement(DxObjectInfo*         replay_object_info,
                                                            D3D12_DRED_ENABLEMENT enablement)
{
    auto replay_object = static_cast<ID3D12DeviceRemovedExtendedDataSettings1*>(replay_object_info->object);
    SetPageFaultEnablement(replay_object, enablement);
}

void Dx12ReplayConsumerBase::SetPageFaultEnablement(ID3D12DeviceRemovedExtendedDataSettings1* dred_settings,
                                                    D3D12_DRED_ENABLEMENT                     enablement)
{
    if (!set_page_fault_enablement_)
    {
        set_page_fault_enablement_ = true;
        dred_settings->SetPageFaultEnablement(enablement);
    }
}

void Dx12ReplayConsumerBase::OverrideEnableDebugLayer(DxObjectInfo* replay_object_info)
{
    auto replay_object = static_cast<ID3D12Debug*>(replay_object_info->object);
    EnableDebugLayer(replay_object);
}

Dx12ReplayConsumerBase::~Dx12ReplayConsumerBase()
{
    // Wait for pending work to complete before destroying resources.
    const DWORD kWaitMilliseconds = 2000;
    if (WaitIdle(kWaitMilliseconds))
    {
        // This needs to be done before parent devices are destroyed
        resource_value_mapper_ = nullptr;
        dump_resources_        = nullptr;
        acceleration_structure_builders_.clear();

        DestroyActiveObjects();
        DestroyActiveWindows();
        DestroyActiveEvents();
        DestroyHeapAllocations();
        if (info_queue_ != nullptr)
        {
            info_queue_->Release();
        }
    }
    else
    {
        GFXRECON_LOG_WARNING(
            "Failed to wait for all command queues to idle before exiting, so GFXReconstruct cannot manually release "
            "DX12 resources prior to exit. This could be caused by a command queue waiting for the signal of a fence "
            "value that was either not captured or not replayed before exit.");
    }
}

void Dx12ReplayConsumerBase::ProcessStateBeginMarker(uint64_t frame_number)
{
    GFXRECON_UNREFERENCED_PARAMETER(frame_number);
    loading_trim_state_ = true;
}

void Dx12ReplayConsumerBase::ProcessStateEndMarker(uint64_t frame_number)
{
    GFXRECON_UNREFERENCED_PARAMETER(frame_number);
    loading_trim_state_ = false;

    // The accel_struct_builder_ is no longer needed after the trim state load is complete.
    accel_struct_builder_ = nullptr;
}

void Dx12ReplayConsumerBase::ProcessFrameEndMarker(uint64_t frame_number)
{
    ++frame_end_marker_count_;
}

void Dx12ReplayConsumerBase::ProcessFillMemoryCommand(uint64_t       memory_id,
                                                      uint64_t       offset,
                                                      uint64_t       size,
                                                      const uint8_t* data)
{
    auto entry = mapped_memory_.find(memory_id);

    if (entry != mapped_memory_.end())
    {
        GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, size);

        auto copy_size      = static_cast<size_t>(size);
        auto mapped_pointer = static_cast<uint8_t*>(entry->second.data_pointer) + offset;

        arm_features_->ApplyFillMemoryResourceAddressCommand(offset, size, data);

        util::platform::MemoryCopy(mapped_pointer, copy_size, data, copy_size);

        ApplyFillMemoryResourceValueCommand(offset, size, data, static_cast<uint8_t*>(entry->second.data_pointer));

        if (resource_value_mapper_ != nullptr)
        {
            resource_value_mapper_->PostProcessFillMemoryCommand(entry->second.resource_id, offset, size, data);
        }
    }
    else
    {
        GFXRECON_LOG_WARNING("Skipping memory fill for unrecognized mapped memory object (ID = %" PRIu64 ")",
                             memory_id);
    }
}

void Dx12ReplayConsumerBase::ProcessFillMemoryResourceValueCommand(
    const format::FillMemoryResourceValueCommandHeader& command_header, const uint8_t* data)
{
    // FillMemoryResourceValueCommands should always be followed by a FillMemoryCommand, and the FillMemoryCommand
    // should use and clear fill_memory_resource_value_info_.
    GFXRECON_ASSERT(fill_memory_resource_value_info_.expected_block_index == 0);

    // The next block should be the FillMemoryCommand the resource data is associated with.
    fill_memory_resource_value_info_.expected_block_index = GetCurrentBlockIndex() + 1;

    GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, command_header.resource_value_count);
    size_t resource_value_count = static_cast<size_t>(command_header.resource_value_count);

    auto types_bytes   = resource_value_count * sizeof(format::ResourceValueType);
    auto offsets_bytes = resource_value_count * sizeof(uint64_t);

    fill_memory_resource_value_info_.types.resize(resource_value_count);
    util::platform::MemoryCopy(fill_memory_resource_value_info_.types.data(),
                               fill_memory_resource_value_info_.types.size() * sizeof(format::ResourceValueType),
                               data,
                               types_bytes);

    fill_memory_resource_value_info_.offsets.resize(resource_value_count);
    util::platform::MemoryCopy(fill_memory_resource_value_info_.offsets.data(),
                               fill_memory_resource_value_info_.offsets.size() * sizeof(uint64_t),
                               data + types_bytes,
                               offsets_bytes);

    // If a FillMemoryResourceValueCommand is encountered, the file has been optimized for DXR and the
    // resource_value_mapper_ is not needed.
    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_ = nullptr;
        if (resource_value_count > 0)
        {
            GFXRECON_LOG_DEBUG("Found data to enable optimized playback of DXR and/or ExecuteIndirect commands.");
        }
        else
        {
            GFXRECON_LOG_DEBUG("This file was processed by the DXR/EI optimizer. It did not contain any DXR/EI "
                               "commands that require additional replay processing.");
        }
    }

    opt_fillmem_ = true;
}

void Dx12ReplayConsumerBase::ProcessCreateHeapAllocationCommand(uint64_t allocation_id, uint64_t allocation_size)
{
    GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, allocation_size);

    auto heap_allocation =
        VirtualAlloc(nullptr, static_cast<size_t>(allocation_size), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    if (heap_allocation != nullptr)
    {
        assert(heap_allocations_.find(allocation_id) == heap_allocations_.end());

        heap_allocations_[allocation_id] = heap_allocation;
    }
    else
    {
        GFXRECON_LOG_ERROR("Failed to create extertnal heap allocation (ID = %" PRIu64 ") of size %" PRIu64,
                           allocation_id,
                           allocation_size);
    }
}

void Dx12ReplayConsumerBase::SetResourceInitInfoState(ResourceInitInfo&                           resource_info,
                                                      const format::InitSubresourceCommandHeader& command_header,
                                                      const uint8_t*                              data)
{
    resource_info.before_states.push_back(
        { static_cast<D3D12_RESOURCE_STATES>(command_header.initial_state), D3D12_RESOURCE_BARRIER_FLAG_NONE });
    resource_info.after_states.push_back({ static_cast<D3D12_RESOURCE_STATES>(command_header.resource_state),
                                           static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(command_header.barrier_flags) });
    resource_info.subresource_offsets.push_back(resource_info.data.size());
    resource_info.subresource_sizes.push_back(command_header.data_size);
    resource_info.data.insert(resource_info.data.end(), data, data + command_header.data_size);
}

HRESULT Dx12ReplayConsumerBase::InitializeLargeBuffer(const ResourceInitInfo&                     resource_info,
                                                      const format::InitSubresourceCommandHeader& command_header,
                                                      const uint8_t*                              data)
{
    using CopyType           = graphics::Dx12ResourceDataUtil::CopyType;
    constexpr auto copy_type = CopyType::kCopyTypeWrite;
    auto*          resource  = resource_info.resource;
    GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, command_header.data_size);
    const auto size = static_cast<size_t>(command_header.data_size);

    auto write = [&](ID3D12Resource* target, const uint8_t* source, size_t byte_count) {
        uint8_t*      mapped = nullptr;
        const HRESULT result = graphics::dx12::MapSubresource(target, 0, &graphics::dx12::kZeroRange, mapped);
        if (SUCCEEDED(result))
        {
            util::platform::MemoryCopy(mapped, byte_count, source, byte_count);
            ApplyFillMemoryResourceValueCommand(0, byte_count, source, mapped);
            target->Unmap(0, nullptr);
        }
        return result;
    };

    const auto initial_state  = static_cast<D3D12_RESOURCE_STATES>(command_header.initial_state);
    const auto final_state    = static_cast<D3D12_RESOURCE_STATES>(command_header.resource_state);
    const bool wrote_directly = resource_info.try_map_and_copy &&
                                graphics::Dx12ResourceDataUtil::IsResourceCpuAccessible(resource, copy_type) &&
                                SUCCEEDED(write(resource, data, size));
    if (wrote_directly && initial_state == final_state)
    {
        return S_OK;
    }

    if ((initial_state | final_state) & D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
    {
        return E_INVALIDARG;
    }

    // Keep an annotated buffer contiguous so resource values can be patched across chunk boundaries.
    const size_t chunk_size = fill_memory_resource_value_info_.types.empty() ? kMaxResourceInitBatchSize : size;
    graphics::dx12::ID3D12ResourceComPtr staging;
    if (!wrote_directly)
    {
        staging = resource_data_util_->CreateStagingBuffer(copy_type, chunk_size);
        if (staging == nullptr)
        {
            return E_OUTOFMEMORY;
        }
    }

    auto device = graphics::dx12::GetDeviceComPtrFromChild<ID3D12Device>(resource);
    if (device == nullptr)
    {
        return E_FAIL;
    }

    D3D12_COMMAND_QUEUE_DESC                 queue_desc = {};
    graphics::dx12::ID3D12CommandQueueComPtr queue;
    graphics::dx12::CommandSet               commands;
    graphics::dx12::ID3D12FenceComPtr        fence;
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT result  = S_OK;
    if (FAILED(result = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        FAILED(result = device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&commands.allocator))) ||
        FAILED(result = device->CreateCommandList(
                   0, queue_desc.Type, commands.allocator, nullptr, IID_PPV_ARGS(&commands.list))) ||
        FAILED(result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        return result;
    }

    auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type       = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = { resource, 0, before, after };
        commands.list->ResourceBarrier(1, &barrier);
    };

    ID3D12Pageable* const pageable    = resource;
    uint64_t              fence_value = 0;
    for (size_t offset = 0; offset < size;)
    {
        if (wrote_directly)
        {
            // CPU writes do not change the GPU state of a mappable CUSTOM buffer.
            transition(initial_state, final_state);
            offset = size;
        }
        else
        {
            const size_t byte_count = std::min(chunk_size, size - offset);
            if (FAILED(result = write(staging, data + offset, byte_count)))
            {
                break;
            }

            // Buffers decay to COMMON between submissions. Apply the captured final state only on the last copy.
            if (offset == 0 && initial_state != D3D12_RESOURCE_STATE_COMMON)
            {
                transition(initial_state, D3D12_RESOURCE_STATE_COMMON);
            }
            commands.list->CopyBufferRegion(resource, offset, staging, 0, byte_count);
            offset += byte_count;
            if (offset == size && final_state != D3D12_RESOURCE_STATE_COMMON &&
                final_state != D3D12_RESOURCE_STATE_COPY_DEST)
            {
                transition(D3D12_RESOURCE_STATE_COPY_DEST, final_state);
            }
        }
        if (FAILED(result = commands.list->Close()) || FAILED(result = device->MakeResident(1, &pageable)))
        {
            break;
        }
        ID3D12CommandList* const lists[] = { commands.list };
        queue->ExecuteCommandLists(1, lists);
        ++fence_value;
        result = queue->Signal(fence, fence_value);
        if (FAILED(result) && FAILED(result = queue->Signal(fence, fence_value)))
        {
            if (SUCCEEDED(device->GetDeviceRemovedReason()))
            {
                // No fence was queued. Keep in-flight objects alive until the fatal replay exits.
                resource->AddRef();
                staging.Detach();
                commands.list.Detach();
                commands.allocator.Detach();
                fence.Detach();
                queue.Detach();
            }
            return result;
        }
        // Verify completion even if the blocking wait fails.
        fence->SetEventOnCompletion(fence_value, nullptr);
        while (fence->GetCompletedValue() < fence_value)
        {
            const HRESULT device_result = device->GetDeviceRemovedReason();
            if (FAILED(device_result))
            {
                return device_result;
            }
            Sleep(1);
        }
        const HRESULT device_result = device->GetDeviceRemovedReason();
        if (FAILED(device_result))
        {
            return device_result;
        }
        if (FAILED(device->Evict(1, &pageable)))
        {
            GFXRECON_LOG_WARNING("Failed to evict resource after initializing resource data.");
        }
        if (offset < size && (FAILED(result = commands.allocator->Reset()) ||
                              FAILED(result = commands.list->Reset(commands.allocator, nullptr))))
        {
            break;
        }
    }
    return result;
}

void Dx12ReplayConsumerBase::ApplyBatchedResourceInitInfo(
    std::unordered_map<ID3D12Resource*, ResourceInitInfo>& resource_infos)
{
    GFXRECON_ASSERT(resource_data_util_);
    if (resource_infos.size() > 0)
    {
        std::unordered_map<ID3D12Resource*, ResourceInitInfo*> swapchain_resource_infos;
        std::unordered_map<ID3D12Resource*, ResourceInitInfo*> others_resource_infos;

        for (auto& resource_info : resource_infos)
        {
            auto object_info = GetObjectInfo(resource_info.second.resource_id);
            if (object_info->extra_info != nullptr)
            {
                auto extra_info = GetExtraInfo<D3D12ResourceInfo>(object_info);
                if (extra_info->swap_chain_id != format::kNullHandleId)
                {
                    swapchain_resource_infos.insert(std::pair(resource_info.first, &resource_info.second));
                }
                else
                {
                    others_resource_infos.insert(std::pair(resource_info.first, &resource_info.second));
                }
            }
        }

        // For copy swapchain buffers:
        // 1. The queue has to been swapchain's queue.
        // 2. One ExecuteCommandLists could work for only one swapchain buffer.
        // 3. The current back buffer index has to match the swapchain buffer.
        // 4. After ExecuteCommandLists, the current back buffer index has to back init.
        // 5. It shouldn't change resource states until all Present are done since Present require
        //    D3D12_RESOURCE_STATE_PRESENT. The before_states supposes to be PRESENT.

        // Although it has only one swapchain mostly, it probably has a plural in some cases.
        std::map<IDXGISwapChain3*, DxgiSwapchainInfo*> swapchain_infos;
        for (const auto& resource_info : swapchain_resource_infos)
        {
            auto object_info               = GetObjectInfo(resource_info.second->resource_id);
            auto extra_info                = GetExtraInfo<D3D12ResourceInfo>(object_info);
            auto swapchain_info            = GetObjectInfo(extra_info->swap_chain_id);
            auto swapchain_extra_info      = GetExtraInfo<DxgiSwapchainInfo>(swapchain_info);
            auto swapchain                 = reinterpret_cast<IDXGISwapChain3*>(swapchain_info->object);
            swapchain_infos[swapchain]     = swapchain_extra_info;
            ID3D12CommandQueue* init_queue = swapchain_extra_info->command_queue;
            if (swapchain_extra_info->virtual_swapchain == nullptr)
            {
                for (auto& state : resource_info.second->before_states)
                {
                    if (state.states != D3D12_RESOURCE_STATE_PRESENT)
                    {
                        GFXRECON_LOG_WARNING(
                            "Initializing Swapchain Buffers. The before state supposed to be COMMON|PRESENT, but it's "
                            "%s",
                            util::ToString<D3D12_RESOURCE_STATES>(state.states).c_str());
                    }
                }

                while (extra_info->replay_buffer_index != swapchain->GetCurrentBackBufferIndex())
                {
                    swapchain->Present(0, 0);
                }
            }

            resource_data_util_->ResetCommandList();
            if (resource_info.first != nullptr)
            {
                resource_data_util_->WriteToResource(resource_info.second->resource,
                                                     resource_info.second->try_map_and_copy,
                                                     resource_info.second->before_states,
                                                     resource_info.second->before_states,
                                                     resource_info.second->data,
                                                     resource_info.second->subresource_offsets,
                                                     resource_info.second->subresource_sizes,
                                                     resource_info.second->staging_resource);
            }
            extra_info->resource_state_infos = resource_info.second->after_states;
            resource_data_util_->CloseCommandList();
            resource_data_util_->ExecuteAndWaitForCommandList(init_queue);
        }

        for (const auto& info : swapchain_infos)
        {
            if (info.second->virtual_swapchain != nullptr)
            {
                continue;
            }

            UINT init_replay_buffer_index = info.second->init_buffer_index;

            while (init_replay_buffer_index != info.first->GetCurrentBackBufferIndex())
            {
                info.first->Present(0, 0);
            }
        }

        for (const auto& resource_info : swapchain_resource_infos)
        {
            auto                object_info          = GetObjectInfo(resource_info.second->resource_id);
            auto                extra_info           = GetExtraInfo<D3D12ResourceInfo>(object_info);
            auto                swapchain_info       = GetObjectInfo(extra_info->swap_chain_id);
            auto                swapchain_extra_info = GetExtraInfo<DxgiSwapchainInfo>(swapchain_info);
            ID3D12CommandQueue* transition_queue     = swapchain_extra_info->command_queue;

            resource_data_util_->ExecuteTransitionCommandList(resource_info.second->resource,
                                                              resource_info.second->before_states,
                                                              resource_info.second->after_states,
                                                              transition_queue);
        }

        resource_data_util_->ResetCommandList();
        for (const auto& resource_info : others_resource_infos)
        {
            if (resource_info.first != nullptr)
            {
                resource_data_util_->WriteToResource(resource_info.second->resource,
                                                     resource_info.second->try_map_and_copy,
                                                     resource_info.second->before_states,
                                                     resource_info.second->after_states,
                                                     resource_info.second->data,
                                                     resource_info.second->subresource_offsets,
                                                     resource_info.second->subresource_sizes,
                                                     resource_info.second->staging_resource);
            }
            auto object_info                 = GetObjectInfo(resource_info.second->resource_id);
            auto extra_info                  = GetExtraInfo<D3D12ResourceInfo>(object_info);
            extra_info->resource_state_infos = resource_info.second->after_states;
        }
        resource_data_util_->CloseCommandList();
        resource_data_util_->ExecuteAndWaitForCommandList();
        resource_infos.clear();
    }
}

void Dx12ReplayConsumerBase::ProcessBeginResourceInitCommand(format::HandleId device_id,
                                                             uint64_t         total_copy_size,
                                                             uint64_t         max_copy_size)
{
    GFXRECON_UNREFERENCED_PARAMETER(total_copy_size);
    GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, max_copy_size);

    auto device = MapObject<ID3D12Device>(device_id);

    resource_data_util_ = std::make_unique<graphics::Dx12ResourceDataUtil>(device, max_copy_size);

    // Wait for any pending reserved resource tile mapping updates to complete.
    for (auto command_queue : trim_state_tile_update_queues_)
    {
        graphics::dx12::WaitForQueue(reinterpret_cast<ID3D12CommandQueue*>(command_queue));
    }

    trim_state_tile_update_queues_.clear();
}

void Dx12ReplayConsumerBase::ProcessEndResourceInitCommand(format::HandleId device_id)
{
    ApplyBatchedResourceInitInfo(resource_init_infos_);
    resource_init_batch_size_ = 0;
    resource_data_util_ = nullptr;
}

void Dx12ReplayConsumerBase::ProcessInitSubresourceCommand(const format::InitSubresourceCommandHeader& command_header,
                                                           const uint8_t*                              data)
{
    auto device_info       = GetObjectInfo(command_header.device_id);
    auto extra_device_info = GetExtraInfo<D3D12DeviceInfo>(device_info);
    auto resource_info     = GetObjectInfo(command_header.resource_id);
    auto resource          = static_cast<ID3D12Resource*>(resource_info->object);

    GFXRECON_ASSERT(MapObject<ID3D12Resource>(command_header.resource_id) == resource);

    ResourceInitInfo resource_init_info = {};
    resource_init_info.resource_id      = command_header.resource_id;
    resource_init_info.resource         = resource;
    bool is_reserved_resource           = false;
    bool is_texture_with_unknown_layout = false;
    auto resource_extra_info =
        resource_info->extra_info != nullptr ? GetExtraInfo<D3D12ResourceInfo>(resource_info) : nullptr;
    if (resource_extra_info != nullptr)
    {
        // Reserved resource has to be uploaded via staging buffer
        is_reserved_resource           = resource_extra_info->is_reserved_resource;
        is_texture_with_unknown_layout = graphics::dx12::IsTextureWithUnknownLayout(resource_extra_info->desc.Dimension,
                                                                                    resource_extra_info->desc.Layout);
    }

    resource_init_info.try_map_and_copy = !is_reserved_resource && !is_texture_with_unknown_layout;

    auto find_resource_info = resource_init_infos_.find(resource);
    if (find_resource_info == resource_init_infos_.end())
    {
        // If no entry exists in resource_init_infos_, this is the first subresource of a new resource.
        GFXRECON_ASSERT(command_header.subresource == 0);

        // Query staging buffer size info.
        size_t                                          subresource_count;
        uint64_t                                        required_data_size;
        std::vector<uint64_t>                           subresource_offsets;
        std::vector<uint64_t>                           subresource_sizes;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> temp_subresource_layouts;
        resource_data_util_->GetResourceCopyInfo(resource,
                                                 subresource_count,
                                                 subresource_offsets,
                                                 subresource_sizes,
                                                 temp_subresource_layouts,
                                                 required_data_size);

        const double max_mem_usage = static_cast<double>(options_.memory_usage) / 100.0;
        if (!resource_init_infos_.empty() &&
            (resource_init_batch_size_ >= kMaxResourceInitBatchSize ||
             required_data_size > kMaxResourceInitBatchSize - resource_init_batch_size_ ||
             !graphics::dx12::IsMemoryAvailable(
                 required_data_size, extra_device_info->adapter3, max_mem_usage, extra_device_info->is_uma)))
        {
            ApplyBatchedResourceInitInfo(resource_init_infos_);
            resource_init_batch_size_ = 0;
        }

        if (command_header.subresource == 0)
        {
            arm_features_->ApplyFillMemoryResourceAddressCommand(0, command_header.data_size, data);
        }

        // Consume large buffers directly from the decoded block rather than keeping a CPU copy.
        if (required_data_size > kMaxResourceInitBatchSize && command_header.subresource == 0 &&
            command_header.data_size == required_data_size && resource_extra_info != nullptr &&
            resource_extra_info->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            if (command_header.barrier_flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
            {
                GFXRECON_LOG_FATAL("Cannot restore the pending split barrier for large DX12 buffer %" PRIu64
                                   ": the snapshot does not record StateBefore.",
                                   command_header.resource_id);
                return;
            }
            const HRESULT result = InitializeLargeBuffer(resource_init_info, command_header, data);
            if (SUCCEEDED(result))
            {
                resource_extra_info->resource_state_infos = {
                    { static_cast<D3D12_RESOURCE_STATES>(command_header.resource_state),
                      static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(command_header.barrier_flags) }
                };
            }
            else
            {
                GFXRECON_LOG_FATAL("Failed to initialize large DX12 buffer %" PRIu64
                                   " (error = %lx). Replay cannot continue.",
                                   command_header.resource_id,
                                   result);
            }
        }
        else
        {
            resource_init_info.staging_resource = resource_data_util_->CreateStagingBuffer(
                graphics::Dx12ResourceDataUtil::CopyType::kCopyTypeWrite, required_data_size);
            SetResourceInitInfoState(resource_init_info, command_header, data);

            if (command_header.subresource == 0)
            {
                ApplyFillMemoryResourceValueCommand(0, command_header.data_size, data, resource_init_info.data.data());
            }

            resource_init_infos_.emplace(resource, std::move(resource_init_info));
            resource_init_batch_size_ += required_data_size;
        }
    }
    else
    {
        // If the resource already has an entry in resource_init_infos_, add the next subresource data.
        GFXRECON_ASSERT(command_header.subresource != 0);
        SetResourceInitInfoState(find_resource_info->second, command_header, data);
    }

    if ((resource_value_mapper_ != nullptr) && (resource != nullptr))
    {
        resource_value_mapper_->PostProcessInitSubresourceCommand(resource, command_header, data);
    }
}

void Dx12ReplayConsumerBase::ProcessInitializeMetaCommand(const format::InitializeMetaCommand& command_header,
                                                          const uint8_t*                       parameters_data)
{
    GFXRECON_ASSERT(command_header.capture_id != format::kNullHandleId);
    auto meta_command_obj = MapObject<ID3D12MetaCommand>(command_header.capture_id);
    GFXRECON_ASSERT(meta_command_obj != nullptr);

    auto device = graphics::dx12::GetDeviceComPtrFromChild<ID3D12Device5>(meta_command_obj);
    if (device != nullptr)
    {
        if ((command_header.block_index == 1) && (resource_data_util_ == nullptr))
        {
            resource_data_util_ = std::make_unique<graphics::Dx12ResourceDataUtil>(device, 0);
            auto hr             = resource_data_util_->ResetCommandList();
            GFXRECON_ASSERT(SUCCEEDED(hr));
        }

        if (command_header.data_size > 0)
        {
            if (meta_command_guids_.find(meta_command_obj) != meta_command_guids_.end())
            {
                MapMetaCommandParameters(device,
                                         meta_command_guids_[meta_command_obj],
                                         D3D12_META_COMMAND_PARAMETER_STAGE_INITIALIZATION,
                                         const_cast<uint8_t*>(parameters_data),
                                         command_header.data_size);
            }
            else
            {
                GFXRECON_LOG_ERROR("Meta command GUID not found in meta command GUID map.");
            }
        }

        if (resource_data_util_ != nullptr)
        {
            resource_data_util_->InitializeMetaCommand(meta_command_obj, parameters_data, command_header.data_size);

            if (command_header.block_index == command_header.total_number_of_initializemetacommand)
            {
                auto hr = resource_data_util_->CloseCommandList();
                if (SUCCEEDED(hr))
                {
                    hr = resource_data_util_->ExecuteAndWaitForCommandList();
                    if (!SUCCEEDED(hr))
                    {
                        GFXRECON_LOG_ERROR("Failed to execute command list for meta command initialization.");
                    }
                }
                else
                {
                    GFXRECON_LOG_ERROR("Failed to close command list for meta command initialization.");
                }
            }
            resource_data_util_ = nullptr;
        }
    }
    else
    {
        GFXRECON_LOG_ERROR("Failed to get ID3D12Device5 from ID3D12MetaCommand object (ID = %" PRIu64 ")",
                           command_header.capture_id);
    }
}

void Dx12ReplayConsumerBase::ProcessFillMemoryResourceAddressCommand(
    const format::arm::FillMemoryResourceAddressCommandHeader& command_header, const uint8_t* data)
{
    // FillMemoryResourceAddressCommands should always be followed by a FillMemoryCommand, and the FillMemoryCommand
    // should use and clear fill_memory_resource_address_info_.
    GFXRECON_ASSERT(fill_memory_resource_address_info_.expected_block_index == 0);

    fill_memory_resource_address_info_.Clear();

    // The next block should be the FillMemoryCommand the resource data is associated with.
    fill_memory_resource_address_info_.expected_block_index = GetCurrentBlockIndex() + 1;

    GFXRECON_CHECK_CONVERSION_DATA_LOSS(size_t, command_header.resource_address_count);
    size_t resource_address_count = static_cast<size_t>(command_header.resource_address_count);

    auto resource_address_bytes = resource_address_count * sizeof(Dx12FillCommandResourceAddress);

    fill_memory_resource_address_info_.resource_addresses.resize(resource_address_count);
    util::platform::MemoryCopy(fill_memory_resource_address_info_.resource_addresses.data(),
                               fill_memory_resource_address_info_.resource_addresses.size() *
                                   sizeof(Dx12FillCommandResourceAddress),
                               data,
                               resource_address_bytes);

    // If a FillMemoryResourceAddressCommand is encountered, the file has been optimized for DXR and the
    // resource_value_mapper_ is not needed.
    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_ = nullptr;
        if (resource_address_count > 0)
        {
            GFXRECON_LOG_DEBUG("Found data to enable optimized playback of DXR and/or ExecuteIndirect commands.");
        }
        else
        {
            GFXRECON_LOG_DEBUG("This file was processed by the DXR/EI optimizer. It did not contain any DXR/EI "
                               "commands that require additional replay processing.");
        }
    }

    opt_fillmem_ = true;
}

void Dx12ReplayConsumerBase::ProcessDx12ResourceAliasingCommand(
    const format::arm::Dx12ResourceAliasingCommandHeader& command_header, const uint8_t* data)
{
    const auto resource_count = static_cast<size_t>(command_header.resources_count);
    if ((resource_count == 0) || (data == nullptr))
    {
        GFXRECON_LOG_WARNING("Ignoring invalid DX12 aliasing metadata block with null payload.");
        return;
    }

    uint64_t max_allocation_size = 0;
    auto*    aliasing_infos      = reinterpret_cast<const format::arm::Dx12ResourceAliasingInfo*>(data);
    for (size_t i = 0; i < resource_count; ++i)
    {
        auto* resource_desc1 = reinterpret_cast<const D3D12_RESOURCE_DESC1*>(aliasing_infos[i].resource_desc);
        if (resource_desc1->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            max_allocation_size = std::max(max_allocation_size, resource_desc1->Width);
            continue;
        }

        for (const auto& [id, device] : active_devices_)
        {
            graphics::dx12::ID3D12Device8ComPtr device8_ptr = nullptr;
            auto*                               device_ptr  = reinterpret_cast<IUnknown*>(const_cast<void*>(device));
            HRESULT                             result      = device_ptr->QueryInterface(IID_PPV_ARGS(&device8_ptr));
            if (SUCCEEDED(result))
            {
                D3D12_RESOURCE_ALLOCATION_INFO1 alloc_info1 = {};
                auto                            alloc_info  = device8_ptr->GetResourceAllocationInfo2(
                    0, 1, reinterpret_cast<const D3D12_RESOURCE_DESC1*>(aliasing_infos[i].resource_desc), &alloc_info1);
                max_allocation_size = std::max(max_allocation_size, alloc_info.SizeInBytes);
            }
        }
    }

    if (max_allocation_size == 0)
    {
        GFXRECON_LOG_WARNING(
            "Failed to determine maximum allocation size for aliased resources. Aliasing metadata will be ignored.");
        return;
    }

    for (size_t i = 0; i < resource_count; ++i)
    {
        aliasing_resource_sizes_[aliasing_infos[i].resource_id] = max_allocation_size;
    }

    opt_fillmem_ = true;
}

void Dx12ReplayConsumerBase::ProcessInitDx12AccelerationStructureCommand(
    const format::InitDx12AccelerationStructureCommandHeader&                           command_header,
    const std::vector<format::InitDx12AccelerationStructureGeometryDesc>&               geometry_descs,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>* build_inputs,
    const uint8_t*                                                                      build_inputs_data)
{
    format::HandleId dest_resource_id = format::kNullHandleId;
    gpu_va_map_.Map(command_header.dest_acceleration_structure_data, &dest_resource_id);
    GFXRECON_ASSERT(dest_resource_id != format::kNullHandleId);

    auto* dest_resource = MapObject<ID3D12Resource>(dest_resource_id);
    GFXRECON_ASSERT(dest_resource);

    auto device = graphics::dx12::GetDeviceComPtrFromChild<ID3D12Device>(dest_resource);
    GFXRECON_ASSERT(device);

    auto dest_resource_object = GetObjectInfo(dest_resource_id);
    GFXRECON_ASSERT(dest_resource_object != nullptr);
    auto extra_resource_info = GetExtraInfo<D3D12ResourceInfo>(dest_resource_object);
    GFXRECON_ASSERT(extra_resource_info != nullptr);
    format::HandleId device_id = extra_resource_info->parent_id;
    assert(device_id != format::kNullHandleId);

    Dx12AccelerationStructureBuilder* accel_struct_builder = nullptr;
    if (acceleration_structure_builders_.find(device_id) == acceleration_structure_builders_.end())
    {
        graphics::dx12::ID3D12Device5ComPtr device5_ptr = nullptr;
        device->QueryInterface(IID_PPV_ARGS(&device5_ptr));
        GFXRECON_ASSERT(device5_ptr);
        auto builder = std::make_unique<Dx12AccelerationStructureBuilder>(std::move(device5_ptr));
        acceleration_structure_builders_.emplace(device_id, std::move(builder));
    }

    accel_struct_builder = acceleration_structure_builders_.at(device_id).get();

    accel_struct_builder->Build(gpu_va_map_, command_header, geometry_descs, build_inputs, build_inputs_data);

    dxr_workload_ = true;
}

void Dx12ReplayConsumerBase::ProcessGetDx12AccelerationStructureSizeCommand(
    const format::arm::GetDx12AccelerationStructureSizeCommandHeader&                   command_header,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>* input_descs)
{
    auto device_object_info = GetObjectInfo(command_header.device_id);
    if ((device_object_info == nullptr) || (device_object_info->object == nullptr))
    {
        return;
    }

    // Check TLAS prune support on the first run if it hasn't been determined yet.
    static UINT64 tlas_prune_max_size = 0;
    if (!tlas_prune_max_size)
    {
        tlas_prune_max_size = arm_features_->GetTlasPruneMaxPrebuildSize(command_header.device_id);
    }

    // non-zero GPU VA must be set for values that will be used.
    const D3D12_GPU_VIRTUAL_ADDRESS kDefaultGpuVa = 1;

    graphics::dx12::ID3D12Device5ComPtr device5_ptr = nullptr;
    device_object_info->object->QueryInterface(IID_PPV_ARGS(&device5_ptr));
    GFXRECON_ASSERT(device5_ptr);

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO replay_info = {};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS  inputs      = *input_descs->GetPointer();

    UINT64 result_data_max_size = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;

    device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
    result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
    result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
    device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
    result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
    result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

    inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
    device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
    result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

    if (command_header.num_instance_descs > 0)
    {
        inputs.Type          = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.NumDescs      = command_header.num_instance_descs;
        inputs.InstanceDescs = kDefaultGpuVa;

        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
        device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
        result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
        result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
        device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
        result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
        result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);

        inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
        device5_ptr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &replay_info);
        result_data_max_size = std::max(result_data_max_size, replay_info.ResultDataMaxSizeInBytes);
    }

    if (inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
    {
        result_data_max_size = std::max(result_data_max_size, tlas_prune_max_size);
    }

    auto accel_struct_builder = GetAccelerationStructureBuilder(device_object_info);
    if (support_memory_allocator_ && (accel_struct_builder != nullptr))
    {
        auto accel_struct_id      = command_header.resource_id;
        auto accel_struct_address = command_header.acceleration_structure_address;

        accel_struct_builder->SetPrebuildInfo(accel_struct_id, accel_struct_address, result_data_max_size, gpu_va_map_);
    }

    opt_fillmem_ = true;
}

void Dx12ReplayConsumerBase::ProcessSetSwapchainImageStateQueueSubmit(ID3D12CommandQueue* command_queue,
                                                                      DxObjectInfo*       swapchain_info,
                                                                      uint32_t            current_buffer_index)
{
    GFXRECON_ASSERT((current_buffer_index != std::numeric_limits<uint32_t>::max()));

    graphics::dx12::ID3D12DeviceComPtr device = nullptr;
    HRESULT                            ret    = command_queue->GetDevice(IID_PPV_ARGS(&device));
    GFXRECON_ASSERT(SUCCEEDED(ret));

    auto swapchain_extra_info               = GetExtraInfo<DxgiSwapchainInfo>(swapchain_info);
    swapchain_extra_info->init_buffer_index = current_buffer_index;
    auto                 swapchain          = static_cast<IDXGISwapChain3*>(swapchain_info->object);
    DXGI_SWAP_CHAIN_DESC swap_chain_desc;
    swapchain->GetDesc(&swap_chain_desc);
    auto buffer_count = swap_chain_desc.BufferCount;

    if (arm_features_->SetVirtualSwapchainInitialIndex(swapchain_info, current_buffer_index))
    {
        return;
    }

    for (uint32_t n = 0; n < buffer_count; ++n)
    {
        // When the index buffer matches the buffer during capture, exit the loop.
        if (n == current_buffer_index)
        {
            break;
        }

        // Validate the assumption that the swapchain buffer index increases by 1 after each swapchain->Present.
        GFXRECON_ASSERT(n == swapchain->GetCurrentBackBufferIndex());

        ret = swapchain->Present(0, 0);
        GFXRECON_ASSERT(SUCCEEDED(ret));

        ret = graphics::dx12::WaitForQueue(command_queue);
        GFXRECON_ASSERT(SUCCEEDED(ret));
    }
    GFXRECON_ASSERT(swapchain->GetCurrentBackBufferIndex() == current_buffer_index);
}

void Dx12ReplayConsumerBase::ProcessSetSwapchainImageStateCommand(
    format::HandleId                                    device_id,
    format::HandleId                                    swapchain_id,
    uint32_t                                            current_buffer_index,
    const std::vector<format::SwapchainImageStateInfo>& image_state)
{
    auto* command_queue  = MapObject<ID3D12CommandQueue>(device_id);
    auto  swapchain_info = GetObjectInfo(swapchain_id);

    if (swapchain_info != nullptr && swapchain_info->object != nullptr && command_queue != nullptr)
    {
        ProcessSetSwapchainImageStateQueueSubmit(command_queue, swapchain_info, current_buffer_index);
    }
    else
    {
        if (command_queue == nullptr)
        {
            GFXRECON_LOG_WARNING("Skipping image acquire for unrecognized ID3D12CommandQueue object (ID = %" PRIu64 ")",
                                 device_id);
        }
        else
        {
            GFXRECON_LOG_WARNING("Skipping image acquire for unrecognized IDXGISwapChain object (ID = %" PRIu64 ")",
                                 swapchain_id);
        }
    }
}

void Dx12ReplayConsumerBase::MapGpuDescriptorHandle(D3D12_GPU_DESCRIPTOR_HANDLE& handle)
{
    object_mapping::MapGpuDescriptorHandle(handle, descriptor_map_);
}

void Dx12ReplayConsumerBase::MapGpuDescriptorHandle(uint8_t* dst_handle_ptr, const uint8_t* src_handle_ptr)
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = {};
    util::platform::MemoryCopy(&handle.ptr,
                               sizeof(D3D12_GPU_DESCRIPTOR_HANDLE::ptr),
                               src_handle_ptr,
                               sizeof(D3D12_GPU_DESCRIPTOR_HANDLE::ptr));
    MapGpuDescriptorHandle(handle);
    util::platform::MemoryCopy(dst_handle_ptr,
                               sizeof(D3D12_GPU_DESCRIPTOR_HANDLE::ptr),
                               &handle.ptr,
                               sizeof(D3D12_GPU_DESCRIPTOR_HANDLE::ptr));
}

void Dx12ReplayConsumerBase::MapCpuDescriptorHandle(D3D12_CPU_DESCRIPTOR_HANDLE& handle)
{
    object_mapping::MapCpuDescriptorHandle(handle, descriptor_map_);
}

void Dx12ReplayConsumerBase::MapCpuDescriptorHandle(uint8_t* dst_handle_ptr, const uint8_t* src_handle_ptr)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
    util::platform::MemoryCopy(&handle.ptr,
                               sizeof(D3D12_CPU_DESCRIPTOR_HANDLE::ptr),
                               src_handle_ptr,
                               sizeof(D3D12_CPU_DESCRIPTOR_HANDLE::ptr));
    MapCpuDescriptorHandle(handle);
    util::platform::MemoryCopy(dst_handle_ptr,
                               sizeof(D3D12_CPU_DESCRIPTOR_HANDLE::ptr),
                               &handle.ptr,
                               sizeof(D3D12_CPU_DESCRIPTOR_HANDLE::ptr));
}

void Dx12ReplayConsumerBase::MapGpuDescriptorHandles(D3D12_GPU_DESCRIPTOR_HANDLE* handles, size_t handles_len)
{
    object_mapping::MapGpuDescriptorHandles(handles, handles_len, descriptor_map_);
}

void Dx12ReplayConsumerBase::MapGpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS& address)
{
    object_mapping::MapGpuVirtualAddress(address, gpu_va_map_);
}

void Dx12ReplayConsumerBase::MapGpuVirtualAddress(uint8_t* dst_address_ptr, const uint8_t* src_address_ptr)
{
    D3D12_GPU_VIRTUAL_ADDRESS address;
    util::platform::MemoryCopy(
        &address, sizeof(D3D12_GPU_VIRTUAL_ADDRESS), src_address_ptr, sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
    MapGpuVirtualAddress(address);
    util::platform::MemoryCopy(
        dst_address_ptr, sizeof(D3D12_GPU_VIRTUAL_ADDRESS), &address, sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
}

void Dx12ReplayConsumerBase::MapGpuVirtualAddresses(D3D12_GPU_VIRTUAL_ADDRESS* addresses, size_t addresses_len)
{
    object_mapping::MapGpuVirtualAddresses(addresses, addresses_len, gpu_va_map_);
}

void Dx12ReplayConsumerBase::RemoveObject(DxObjectInfo* info)
{
    if (info != nullptr)
    {
        arm_features_->ForgetPlaceholder(info->capture_id);
        DestroyObjectExtraInfo(info, true);
        object_mapping::RemoveObject(info->capture_id, &object_info_table_);
    }
}

void Dx12ReplayConsumerBase::SetDumpTarget(TrackDumpDrawCall& track_dump_target)
{
    if (!dump_resources_)
    {
        auto get_object_func = std::bind(&Dx12ReplayConsumerBase::GetObjectInfo, this, std::placeholders::_1);
        dump_resources_      = std::make_unique<Dx12DumpResources>(get_object_func, gpu_va_map_, options_);
    }
    dump_resources_->SetDumpTarget(track_dump_target);
}

void Dx12ReplayConsumerBase::CheckReplayResult(const char* call_name, HRESULT capture_result, HRESULT replay_result)
{
    if (support_memory_allocator_)
    {
        arm_features_->CheckReplayResult(call_name, capture_result, replay_result);
        return;
    }

    if (capture_result != replay_result)
    {
        if ((replay_result == DXGI_ERROR_DEVICE_REMOVED) || (replay_result == D3D12_ERROR_INVALID_REDIST))
        {
            GFXRECON_LOG_FATAL(
                "%s returned %s, which does not match the value returned at capture %s. Replay cannot continue.",
                call_name,
                enumutil::GetResultValueString(replay_result).c_str(),
                enumutil::GetResultValueString(capture_result).c_str());
        }
        else
        {
            GFXRECON_LOG_WARNING("%s returned %s, which does not match the value returned at capture %s.",
                                 call_name,
                                 enumutil::GetResultValueString(replay_result).c_str(),
                                 enumutil::GetResultValueString(capture_result).c_str());
        }
    }
}

FARPROC
Dx12ReplayConsumerBase::GetReplayCallback(uint64_t callback_id, format::ApiCallId call_id, const char* call_name)
{
    GFXRECON_UNREFERENCED_PARAMETER(callback_id);

    switch (call_id)
    {
        case format::ApiCallId::ApiCall_ID3DDestructionNotifier_RegisterDestructionCallback:
            return reinterpret_cast<FARPROC>(ReplayDestructionCallback);
        case format::ApiCallId::ApiCall_ID3D12InfoQueue1_RegisterMessageCallback:
            return reinterpret_cast<FARPROC>(ReplayMessageFunc);
        default:
            GFXRECON_LOG_WARNING("No replay callback available for %s", call_name);
            break;
    }

    return nullptr;
}

void* Dx12ReplayConsumerBase::PreProcessExternalObject(uint64_t          object_id,
                                                       format::ApiCallId call_id,
                                                       const char*       call_name)
{
    void* object = nullptr;
    switch (call_id)
    {
        case format::ApiCallId::ApiCall_IDXGIFactory2_RegisterStereoStatusEvent:
        case format::ApiCallId::ApiCall_IDXGIFactory2_RegisterOcclusionStatusEvent:
        case format::ApiCallId::ApiCall_IDXGIAdapter3_RegisterHardwareContentProtectionTeardownStatusEvent:
        case format::ApiCallId::ApiCall_IDXGIAdapter3_RegisterVideoMemoryBudgetChangeNotificationEvent:
        case format::ApiCallId::ApiCall_IDXGIFactory7_RegisterAdaptersChangedEvent:
            object = GetEventObject(object_id, false);
            break;
        case format::ApiCallId::ApiCall_IDXGIFactory_MakeWindowAssociation:
        {
            auto entry = window_handles_.find(object_id);
            if (entry != window_handles_.end())
            {
                object = entry->second;
            }
            break;
        }
        case format::ApiCallId::ApiCall_ID3DDestructionNotifier_RegisterDestructionCallback:
        case format::ApiCallId::ApiCall_ID3D12InfoQueue1_RegisterMessageCallback:
            // These are pointers to user data for callback functions. Return nullptr for the replay callbacks that
            // don't expect user data.
            break;
        case format::ApiCallId::ApiCall_ID3D12Device_OpenSharedHandle:
        {
            auto entry = shared_handles_.find(object_id);
            if (entry != shared_handles_.end())
            {
                object = entry->second;
            }
            else
            {
                GFXRECON_LOG_DEBUG("%s: Unable to retrieve NTHandle.", call_name);
            }
            break;
        }
        default:
            GFXRECON_LOG_WARNING("Skipping object handle mapping for unsupported external object type processed by %s",
                                 call_name);
            break;
    }
    return object;
}

void Dx12ReplayConsumerBase::PostProcessExternalObject(
    HRESULT replay_result, void** object, uint64_t* object_id, format::ApiCallId call_id, const char* call_name)
{
    switch (call_id)
    {
        case format::ApiCallId::ApiCall_IDXGISurface1_GetDC:
        case format::ApiCallId::ApiCall_IDXGIFactory_GetWindowAssociation:
        case format::ApiCallId::ApiCall_IDXGISwapChain1_GetHwnd:
            break;
        case format::ApiCallId::ApiCall_IDXGIResource_GetSharedHandle:
        case format::ApiCallId::ApiCall_IDXGIResource1_CreateSharedHandle:
        case format::ApiCallId::ApiCall_ID3D12Device_CreateSharedHandle:
        case format::ApiCallId::ApiCall_ID3D12Device_OpenSharedHandleByName:
            if (SUCCEEDED(replay_result) && (object_id != nullptr) && (object != nullptr))
            {
                shared_handles_.insert(std::make_pair(*object_id, *object));
            }
            break;
        default:
            GFXRECON_LOG_WARNING("Skipping object handle mapping for unsupported external object type processed by %s",
                                 call_name);
            break;
    }
}

ULONG Dx12ReplayConsumerBase::OverrideAddRef(DxObjectInfo* replay_object_info, ULONG original_result)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto object = replay_object_info->object;

    ++(replay_object_info->ref_count);

    return object->AddRef();
}

void Dx12ReplayConsumerBase::PostRelease(const format::HandleId object_id,
                                         const format::HandleId device_id,
                                         const DxObjectInfoType type)
{
    if ((object_id == format::kNullHandleId) || (device_id == format::kNullHandleId))
    {
        return;
    }

    if ((type != DxObjectInfoType::kID3D12ResourceInfo) && (type != DxObjectInfoType::kID3D12HeapInfo))
    {
        return;
    }

    if (!support_memory_allocator_)
    {
        return;
    }

    resource_buffer_widths_.erase(object_id);

    auto device_object = GetObjectInfo(device_id);
    if (device_object != nullptr)
    {
        auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
        if (device_info != nullptr)
        {
            auto allocator = device_info->allocator.get();
            if (allocator != nullptr)
            {
                allocator->Release(nullptr, object_id);
            }
        }
    }
}

ULONG Dx12ReplayConsumerBase::OverrideRelease(DxObjectInfo* replay_object_info, ULONG original_result)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) &&
           (replay_object_info->ref_count > 0));

    auto object    = replay_object_info->object;
    auto object_id = replay_object_info->capture_id;
    auto device_id = format::kNullHandleId;
    auto info_type = DxObjectInfoType::kUnused;
    if (replay_object_info->extra_info != nullptr)
    {
        device_id = replay_object_info->extra_info->parent_id;
        info_type = replay_object_info->extra_info->extra_info_type;
    }

    --(replay_object_info->ref_count);
    if (replay_object_info->ref_count < original_result)
    {
        for (ULONG i = replay_object_info->ref_count; i < original_result; ++i)
        {
            object->AddRef();
        }
        replay_object_info->ref_count = original_result;
    }

    if ((replay_object_info->ref_count == 0) && (replay_object_info->extra_ref == 0))
    {
        if ((replay_object_info->extra_info != nullptr) &&
            (replay_object_info->extra_info->extra_info_type == DxObjectInfoType::kID3D12DeviceInfo))
        {
            active_devices_.erase(object_id);
        }

        if ((replay_object_info->extra_info != nullptr) &&
            (replay_object_info->extra_info->extra_info_type == DxObjectInfoType::kID3D12ResourceInfo))
        {
            auto accel_struct_builder = GetAccelerationStructureBuilder(replay_object_info);
            if (support_memory_allocator_ && (accel_struct_builder != nullptr))
            {
                accel_struct_builder->ReleaseAccelerationStructureBuffer(object_id, gpu_va_map_);
            }
        }

        RemoveObject(replay_object_info);

        auto replay_result = object->Release();

        // If the object has been released, remove it from the rebind DMA mapping.
        PostRelease(object_id, device_id, info_type);

        return replay_result;
    }

    return object->Release();
}

HRESULT Dx12ReplayConsumerBase::OverrideMakeWindowAssociation(DxObjectInfo* replay_object_info,
                                                              HRESULT       original_result,
                                                              uint64_t      window_id,
                                                              UINT          flags)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    auto window =
        static_cast<HWND>(PreProcessExternalObject(window_id,
                                                   format::ApiCallId::ApiCall_IDXGIFactory_MakeWindowAssociation,
                                                   "IDXGIFactory_MakeWindowAssociation"));
    return arm_features_->MakeWindowAssociation(static_cast<IDXGIFactory*>(replay_object_info->object), window, flags);
}

void Dx12ReplayConsumerBase::PrePresent(DxObjectInfo* swapchain_object_info, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST)
    {
        dxgi_present_test_++;
    }
    else if (screenshot_handler_ != nullptr)
    {
        if (screenshot_handler_->IsScreenshotFrame())
        {
            if ((frame_end_marker_count_ > 0) &&
                (screenshot_handler_->GetCurrentFrame() != (frame_end_marker_count_ + 1)))
            {
                GFXRECON_LOG_WARNING_ONCE("Detected mismatch between frame counts and frame markers. Screenshot frame "
                                          "indexing may have changed since capture.");
            }

            auto swapchain            = static_cast<IDXGISwapChain*>(swapchain_object_info->object);
            auto swapchain_extra_info = GetExtraInfo<DxgiSwapchainInfo>(swapchain_object_info);

            if (swapchain_extra_info && swapchain_extra_info->command_queue)
            {
                graphics::dx12::TakeScreenshot(frame_buffer_renderer_,
                                               swapchain_extra_info->command_queue,
                                               swapchain,
                                               screenshot_handler_->GetCurrentFrame(),
                                               screenshot_file_prefix_,
                                               screenshot_format_);
            }
            else
            {
                GFXRECON_LOG_ERROR("Failed to get the ID3D12CommandQueue associated with the presented swap chain. "
                                   "GFXReconstruct is unable to take a screenshot.");
            }
        }
        screenshot_handler_->EndFrame();
    }
}

void Dx12ReplayConsumerBase::PostPresent()
{
    ReadDebugMessages();
    arm_features_->LogFrameDebugInfo();
}

HRESULT Dx12ReplayConsumerBase::OverridePresent(DxObjectInfo* replay_object_info,
                                                HRESULT       original_result,
                                                UINT          sync_interval,
                                                UINT          flags)
{
    auto replay_object = static_cast<IDXGISwapChain*>(replay_object_info->object);
    PrePresent(replay_object_info, flags);
    auto result = replay_object->Present(sync_interval, flags);
    if ((flags & DXGI_PRESENT_TEST) == 0)
    {
        PostPresent();
    }

    return result;
}

HRESULT
Dx12ReplayConsumerBase::OverridePresent1(DxObjectInfo*                                          replay_object_info,
                                         HRESULT                                                original_result,
                                         UINT                                                   sync_interval,
                                         UINT                                                   flags,
                                         StructPointerDecoder<Decoded_DXGI_PRESENT_PARAMETERS>* present_parameters)
{
    auto replay_object = static_cast<IDXGISwapChain1*>(replay_object_info->object);
    PrePresent(replay_object_info, flags);
    auto result = replay_object->Present1(sync_interval, flags, present_parameters->GetPointer());
    if ((flags & DXGI_PRESENT_TEST) == 0)
    {
        PostPresent();
    }

    return result;
}

UINT Dx12ReplayConsumerBase::OverrideGetCurrentBackBufferIndex(DxObjectInfo* replay_object_info, UINT original_result)
{
    return arm_features_->GetVirtualSwapchainCurrentBackBufferIndex(replay_object_info, original_result);
}

HRESULT
Dx12ReplayConsumerBase::OverrideGetFullscreenDesc(DxObjectInfo* replay_object_info,
                                                  HRESULT       original_result,
                                                  StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_FULLSCREEN_DESC>* pDesc)
{
    return arm_features_->GetFullscreenDesc(replay_object_info, original_result, pDesc);
}

HRESULT Dx12ReplayConsumerBase::OverrideGetHwnd(DxObjectInfo*                    replay_object_info,
                                                HRESULT                          original_result,
                                                PointerDecoder<uint64_t, void*>* pHwnd)
{
    return arm_features_->GetHwnd(replay_object_info, original_result, pHwnd);
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateSwapChainForHwnd(
    DxObjectInfo*                                                  replay_object_info,
    HRESULT                                                        original_result,
    DxObjectInfo*                                                  device_info,
    uint64_t                                                       hwnd_id,
    StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC1>*           desc,
    StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_FULLSCREEN_DESC>* full_screen_desc,
    DxObjectInfo*                                                  restrict_to_output_info,
    HandlePointerDecoder<IDXGISwapChain1*>*                        swapchain)
{
    GFXRECON_ASSERT((desc != nullptr) && (full_screen_desc != nullptr));

    return arm_features_->CreateSwapChainForReplay(replay_object_info,
                                                   original_result,
                                                   device_info,
                                                   hwnd_id,
                                                   hwnd_id,
                                                   desc->GetPointer(),
                                                   full_screen_desc->GetPointer(),
                                                   restrict_to_output_info,
                                                   swapchain);
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateSwapChain(DxObjectInfo*                                       replay_object_info,
                                                HRESULT                                             original_result,
                                                DxObjectInfo*                                       device_info,
                                                StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC>* desc,
                                                HandlePointerDecoder<IDXGISwapChain*>*              swapchain)
{
    assert(desc != nullptr);

    return arm_features_->CreateSwapChainForReplay(replay_object_info, original_result, device_info, desc, swapchain);
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateSwapChainForCoreWindow(DxObjectInfo* replay_object_info,
                                                             HRESULT       original_result,
                                                             DxObjectInfo* device_info,
                                                             DxObjectInfo* window_info,
                                                             StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC1>* desc,
                                                             DxObjectInfo* restrict_to_output_info,
                                                             HandlePointerDecoder<IDXGISwapChain1*>* swapchain)
{
    GFXRECON_ASSERT(desc != nullptr);

    GFXRECON_UNREFERENCED_PARAMETER(window_info);

    return arm_features_->CreateSwapChainForCoreWindow(
        replay_object_info, original_result, device_info, desc, restrict_to_output_info, swapchain);
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateSwapChainForComposition(DxObjectInfo* replay_object_info,
                                                              HRESULT       original_result,
                                                              DxObjectInfo* device_info,
                                                              StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC1>* desc,
                                                              DxObjectInfo* restrict_to_output_info,
                                                              HandlePointerDecoder<IDXGISwapChain1*>* swapchain)
{
    GFXRECON_ASSERT(desc != nullptr);

    return arm_features_->CreateSwapChainForCapturedComposition(
        replay_object_info, original_result, device_info, desc, restrict_to_output_info, swapchain);
}

HRESULT Dx12ReplayConsumerBase::OverrideEnumAdapterByLuid(DxObjectInfo*                replay_object_info,
                                                          HRESULT                      original_result,
                                                          Decoded_LUID                 adapter_luid,
                                                          Decoded_GUID                 riid,
                                                          HandlePointerDecoder<void*>* adapter)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) &&
                    (adapter_luid.decoded_value != nullptr) && (riid.decoded_value != nullptr) && (adapter != nullptr));

    auto luid = GetAdapterLuid(*adapter_luid.decoded_value);

    return reinterpret_cast<IDXGIFactory4*>(replay_object_info->object)
        ->EnumAdapterByLuid(luid, *riid.decoded_value, adapter->GetHandlePointer());
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateDXGIFactory2(HRESULT                      original_result,
                                                           UINT                         flags,
                                                           Decoded_GUID                 riid,
                                                           HandlePointerDecoder<void*>* factory)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert(factory != nullptr);

    if (options_.enable_validation_layer)
    {
        flags |= DXGI_CREATE_FACTORY_DEBUG;
    }
    auto replay_result = CreateDXGIFactory2(flags, *riid.decoded_value, factory->GetHandlePointer());

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideDXGIGetDebugInterface(HRESULT                      original_result,
                                                              Decoded_GUID                 riid,
                                                              HandlePointerDecoder<void*>* debug)
{
    using PFN_DXGIGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto    replay_result           = E_FAIL;
    HMODULE module                  = GetModuleHandleA("dxgidebug.dll");
    if (module)
    {
        PFN_DXGIGetDebugInterface dxgi_debug_interface =
            reinterpret_cast<PFN_DXGIGetDebugInterface>(GetProcAddress(module, "DXGIGetDebugInterface"));
        if (dxgi_debug_interface)
        {
            replay_result = dxgi_debug_interface(*riid.decoded_value, debug->GetHandlePointer());
        }
    }

    if (replay_result == E_FAIL)
    {
        // The debug interface DXGIGetDebugInterface is not supported, using DXGIGetDebugInterface1 instead it.
        replay_result = DXGIGetDebugInterface1(0, *riid.decoded_value, debug->GetHandlePointer());
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideD3D12CreateDevice(HRESULT                      original_result,
                                                          DxObjectInfo*                adapter_info,
                                                          D3D_FEATURE_LEVEL            minimum_feature_level,
                                                          Decoded_GUID                 riid,
                                                          HandlePointerDecoder<void*>* device)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device != nullptr);

    IUnknown* adapter = GetCreateDeviceAdapter(adapter_info);

    auto replay_result = E_FAIL;
#ifdef GFXRECON_AGS_SUPPORT
    if (options_.ags_inject_markers)
    {
        AGSDX12DeviceCreationParams creation_params = {};
        creation_params.pAdapter                    = GetAdapter();
        creation_params.iid                         = IID_ID3D12Device;
        creation_params.FeatureLevel                = minimum_feature_level;

        AGSDX12ExtensionParams extension_params = {};
        AGSDX12ReturnedParams  returned_params  = {};

        // Create AGS device for marker injection
        AGSReturnCode ags_return = agsDriverExtensionsDX12_CreateDevice(
            ags_marker_injector_->Context(), &creation_params, &extension_params, &returned_params);

        if (ags_return == AGS_SUCCESS)
        {
            GFXRECON_LOG_DEBUG("Created AGS device.");

            if (device->GetHandlePointer() != nullptr)
            {
                *device->GetHandlePointer() = returned_params.pDevice;
            }

            replay_result = S_OK;

            if (returned_params.extensionsSupported.userMarkers == 0)
            {
                GFXRECON_LOG_WARNING("Device does not support the AGS marker extension. Marker injection disabled.");

                options_.ags_inject_markers = false;
            }
        }
        else
        {
            GFXRECON_LOG_WARNING("Failed to create AGS device, so falling back to creation of regular ID3D12Device. "
                                 "Marker injection disabled.");

            options_.ags_inject_markers = false;

            replay_result =
                D3D12CreateDevice(adapter, minimum_feature_level, *riid.decoded_value, device->GetHandlePointer());
        }
    }
    else
#endif
    {
        replay_result =
            D3D12CreateDevice(adapter, minimum_feature_level, *riid.decoded_value, device->GetHandlePointer());
    }

    if (SUCCEEDED(replay_result) && !device->IsNull())
    {
        InitializeD3D12Device(device);

        format::HandleId device_id     = *(device->GetPointer());
        void*            device_handle = *(device->GetHandlePointer());
        InitializeResourceAllocator(adapter, device_handle, device);
        active_devices_.emplace(device_id, device_handle);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideD3D12DeviceFactoryCreateDevice(DxObjectInfo*     replay_object_info,
                                                                       HRESULT           original_result,
                                                                       DxObjectInfo*     adapter_info,
                                                                       D3D_FEATURE_LEVEL minimum_feature_level,
                                                                       Decoded_GUID      riid,
                                                                       HandlePointerDecoder<void*>* device)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (device != nullptr));

    IUnknown* adapter = GetCreateDeviceAdapter(adapter_info);

    auto device_factory = static_cast<ID3D12DeviceFactory*>(replay_object_info->object);
    auto replay_result =
        device_factory->CreateDevice(adapter, minimum_feature_level, *riid.decoded_value, device->GetHandlePointer());

    if (SUCCEEDED(replay_result) && !device->IsNull())
    {
        InitializeD3D12Device(device);

        format::HandleId device_id     = *(device->GetPointer());
        void*            device_handle = *(device->GetHandlePointer());
        InitializeResourceAllocator(adapter, device_handle, device);
        active_devices_.emplace(device_id, device_handle);
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::ProcessDxgiAdapterInfo(const format::DxgiAdapterInfoCommandHeader& adapter_info_header)
{
    // Only check this if the block is not of a software adapter
    if (graphics::dx12::IsSoftwareAdapter(adapter_info_header.adapter_desc) == false)
    {
        // Only do this check if replay-time adapters have been tracked
        if (adapters_.empty() == false)
        {
            bool found_matching_active_adapter = false;

            // Iterate through all available hardware adapters (during replay)
            for (const auto& adapter : adapters_)
            {
                const format::DxgiAdapterDesc& replay_adapter_desc = adapter.second.internal_desc;

                // If this adapter was marked as active by CreateDevice (during replay)
                if (adapter.second.active == true)
                {
                    std::string replay_adapter_str =
                        gfxrecon::util::Char16ArrayToString(replay_adapter_desc.Description);

                    GFXRECON_LOG_INFO("Active replay-time adapter: [Adapter %u] [%s] [DeviceID 0x%x] [VendorId 0x%x]",
                                      adapter.second.adapter_idx,
                                      replay_adapter_str.c_str(),
                                      replay_adapter_desc.DeviceId,
                                      replay_adapter_desc.VendorId);
                    // Check if this adapter was marked active (during capture)
                    if ((adapter_info_header.adapter_desc.VendorId == replay_adapter_desc.VendorId) &&
                        (adapter_info_header.adapter_desc.DeviceId == replay_adapter_desc.DeviceId))
                    {
                        found_matching_active_adapter = true;
                        break;
                    }
                }
            }

            if (found_matching_active_adapter == false)
            {
                GFXRECON_LOG_WARNING("Mismatch:");

                std::string capture_adapter_str =
                    gfxrecon::util::Char16ArrayToString(adapter_info_header.adapter_desc.Description);

                GFXRECON_LOG_WARNING("Capture-time adapter: [%s] [DeviceID 0x%x] [VendorId 0x%x]",
                                     capture_adapter_str.c_str(),
                                     adapter_info_header.adapter_desc.DeviceId,
                                     adapter_info_header.adapter_desc.VendorId);

                // Only found one adapter for replay
                if (adapters_.size() == 1)
                {
                    format::DxgiAdapterDesc replay_adapter_desc = adapters_.begin()->second.internal_desc;

                    std::string replay_adapter_str =
                        gfxrecon::util::Char16ArrayToString(replay_adapter_desc.Description);

                    GFXRECON_LOG_WARNING("Replay-time adapter: [%s] [DeviceID 0x%x] [VendorId 0x%x]",
                                         replay_adapter_str.c_str(),
                                         replay_adapter_desc.DeviceId,
                                         replay_adapter_desc.VendorId);
                }

                // Multiple adapters available during replay
                else if (adapters_.size() > 1)
                {
                    GFXRECON_LOG_WARNING("Available replay-time adapters:");
                    for (const auto& adapter : adapters_)
                    {
                        format::DxgiAdapterDesc replay_adapter_desc = adapter.second.internal_desc;

                        std::string replay_adapter_str =
                            gfxrecon::util::Char16ArrayToString(replay_adapter_desc.Description);

                        GFXRECON_LOG_WARNING("[Adapter %u] [%s] [DeviceID 0x%x] [VendorId 0x%x]",
                                             adapter.second.adapter_idx,
                                             replay_adapter_str.c_str(),
                                             replay_adapter_desc.DeviceId,
                                             replay_adapter_desc.VendorId);
                    }
                }

                GFXRECON_LOG_WARNING("Recorded instructions contain data aimed for the capture-time GPU.");

                if (options_.enable_d3d12_two_pass_replay)
                {
                    GFXRECON_LOG_INFO("The \"-m realign\" option has been deprecated.");
                }
            }
            else
            {
                GFXRECON_LOG_DEBUG("Match: replay-time GPU vs capture-time GPU");
            }
        }
    }
}

IUnknown* Dx12ReplayConsumerBase::GetCreateDeviceAdapter(DxObjectInfo* adapter_info)
{
    if ((render_adapter_ == nullptr) && (adapter_info != nullptr))
    {
        return adapter_info->object;
    }

    return render_adapter_;
}

void Dx12ReplayConsumerBase::InitializeD3D12Device(HandlePointerDecoder<void*>* device)
{
    GFXRECON_ASSERT((device != nullptr) && !device->IsNull());

    auto device_info = std::make_unique<D3D12DeviceInfo>();
    auto device_ptr  = reinterpret_cast<ID3D12Device*>(*device->GetHandlePointer());

    graphics::dx12::GetAdapterAndIndexbyDevice(
        reinterpret_cast<ID3D12Device*>(device_ptr), device_info->adapter3, device_info->adapter_node_index, adapters_);
    device_info->is_uma = graphics::dx12::IsUma(device_ptr);

    SetExtraInfo(device, std::move(device_info));

    graphics::dx12::MarkActiveAdapter(device_ptr, adapters_);
}

void Dx12ReplayConsumerBase::InitializeResourceAllocator(const IUnknown*              adapter,
                                                         const void*                  device,
                                                         HandlePointerDecoder<void*>* decoder)
{
    auto allocator = options_.create_resource_allocator();
    if (adapter == nullptr)
    {
        adapter = GetAdapter();
    }

    HRESULT result = allocator->Initialize(adapter, device);

    if (result != S_OK)
    {
        GFXRECON_LOG_FATAL("Failed to initialize memory allocator.  Replay cannot continue.");
    }

    auto device_info       = static_cast<DxObjectInfo*>(decoder->GetConsumerData(0));
    auto extra_device_info = GetExtraInfo<D3D12DeviceInfo>(device_info);
    if (device_info != nullptr && extra_device_info != nullptr)
    {
        extra_device_info->allocator = std::unique_ptr<Dx12ResourceAllocator>(allocator);
        support_memory_allocator_    = extra_device_info->allocator->SupportD3D12MemoryAllocator();
        if (support_memory_allocator_)
        {
            resource_value_mapper_ = nullptr;
            GFXRECON_LOG_DEBUG_ONCE(
                "Using resource rebind mode, DXR gfxr must be optimized; resource value mapper disabled.");
        }
    }
    else
    {
        GFXRECON_LOG_FATAL("Failed to get extra device object info.  Replay cannot continue.");
    }
}

Dx12AccelerationStructureBuilder*
Dx12ReplayConsumerBase::GetAccelerationStructureBuilder(const DxObjectInfo* replay_object_info)
{
    if ((replay_object_info == nullptr) || (replay_object_info->object == nullptr))
    {
        GFXRECON_LOG_ERROR("Invalid DxObjectInfo in GetAccelerationStructureBuilder.");
        return nullptr;
    }

    format::HandleId device_id = format::kNullHandleId;
    if (replay_object_info->extra_info != nullptr)
    {
        if (replay_object_info->extra_info->extra_info_type == DxObjectInfoType::kID3D12DeviceInfo)
        {
            device_id = replay_object_info->capture_id;
        }
        else
        {
            device_id = replay_object_info->extra_info->parent_id;
        }

        if ((device_id == format::kNullHandleId) &&
            (replay_object_info->extra_info->extra_info_type == DxObjectInfoType::kID3D12ResourceInfo))
        {
            // If the parent device id is null, it should be a swapchain buffer, it does not have a builder.
            return nullptr;
        }
    }

    if (device_id == format::kNullHandleId)
    {
        GFXRECON_LOG_ERROR("Failed to get device id for object_id %" PRIu64 " in GetAccelerationStructureBuilder.",
                           replay_object_info->capture_id);
        return nullptr;
    }

    if (acceleration_structure_builders_.find(device_id) == acceleration_structure_builders_.end())
    {
        auto* device = MapObject<ID3D12Device>(device_id);
        GFXRECON_ASSERT(device);

        graphics::dx12::ID3D12Device5ComPtr device5_ptr = nullptr;
        device->QueryInterface(IID_PPV_ARGS(&device5_ptr));
        if (device5_ptr != nullptr)
        {
            auto builder = std::make_unique<Dx12AccelerationStructureBuilder>(std::move(device5_ptr));
            acceleration_structure_builders_.emplace(device_id, std::move(builder));
        }
        else
        {
            GFXRECON_LOG_ERROR("Failed to query ID3D12Device5 interface in GetAccelerationStructureBuilder.");
            return nullptr;
        }
    }

    return acceleration_structure_builders_.at(device_id).get();
}

void Dx12ReplayConsumerBase::DetectAdapters()
{
    graphics::dx12::IDXGIFactory1ComPtr factory1 = nullptr;

    HRESULT result = CreateDXGIFactory1(IID_PPV_ARGS(&factory1));

    if (SUCCEEDED(result))
    {
        graphics::dx12::TrackAdapters(result, reinterpret_cast<void**>(&factory1.GetInterfacePtr()), adapters_);
        render_adapter_ = graphics::dx12::GetAdapterbyIndex(adapters_, options_.override_gpu_index);
    }
}

void Dx12ReplayConsumerBase::AddAdapterLuid(const LUID& capture_luid, const LUID& replay_luid)
{
    auto key = pack_luid(capture_luid);

    if (key != 0)
    {
        adapter_luid_map_.insert(std::make_pair(key, replay_luid));
    }
}

LUID Dx12ReplayConsumerBase::GetAdapterLuid(const LUID& capture_luid)
{
    auto key   = pack_luid(capture_luid);
    auto value = adapter_luid_map_.find(key);

    if (value != adapter_luid_map_.end())
    {
        return value->second;
    }

    GFXRECON_LOG_DEBUG("Failed to map LUID for capture value %" PRIx64, key);

    return capture_luid;
}

void Dx12ReplayConsumerBase::InitCommandQueueExtraInfo(format::HandleId             device_id,
                                                       ID3D12Device*                device,
                                                       HandlePointerDecoder<void*>* command_queue_decoder)
{
    auto command_queue_info = std::make_unique<D3D12CommandQueueInfo>();

    // Create the fence used for when command queues require sync after command list execution.
    // Note that this fence is used only for waiting on command list execution. When needed, it will be signalled by
    // the command queue in OverrideExecuteCommandLists and wait on in WaitForCommandListExecution.
    auto fence_result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&command_queue_info->sync_fence));

    if (SUCCEEDED(fence_result))
    {
        command_queue_info->sync_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    }
    else
    {
        GFXRECON_LOG_ERROR("Failed to create ID3D12Fence object used to sync after command list execution.");
    }

    command_queue_info->parent_id = device_id;

    SetExtraInfo(command_queue_decoder, std::move(command_queue_info));
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommandQueue(DxObjectInfo* replay_object_info,
                                                           HRESULT       original_result,
                                                           StructPointerDecoder<Decoded_D3D12_COMMAND_QUEUE_DESC>* desc,
                                                           Decoded_GUID                                            riid,
                                                           HandlePointerDecoder<void*>* command_queue)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (desc != nullptr) &&
                    (command_queue != nullptr));

    auto replay_object = static_cast<ID3D12Device*>(replay_object_info->object);
    auto replay_result =
        replay_object->CreateCommandQueue(desc->GetPointer(), *riid.decoded_value, command_queue->GetHandlePointer());

    if (SUCCEEDED(replay_result))
    {
        InitCommandQueueExtraInfo(replay_object_info->capture_id, replay_object, command_queue);
    }

    return replay_result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateCommandQueue1(DxObjectInfo* device9_object_info,
                                                    HRESULT       original_result,
                                                    StructPointerDecoder<Decoded_D3D12_COMMAND_QUEUE_DESC>* desc,
                                                    Decoded_GUID                                            creator_id,
                                                    Decoded_GUID                                            riid,
                                                    HandlePointerDecoder<void*>* command_queue_decoder)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT((device9_object_info != nullptr) && (device9_object_info->object != nullptr) && (desc != nullptr) &&
                    (command_queue_decoder != nullptr));

    auto device9       = static_cast<ID3D12Device9*>(device9_object_info->object);
    auto replay_result = device9->CreateCommandQueue1(
        desc->GetPointer(), *creator_id.decoded_value, *riid.decoded_value, command_queue_decoder->GetHandlePointer());

    if (SUCCEEDED(replay_result))
    {
        InitCommandQueueExtraInfo(device9_object_info->capture_id, device9, command_queue_decoder);
    }

    return replay_result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateDescriptorHeap(DxObjectInfo* replay_object_info,
                                                     HRESULT       original_result,
                                                     StructPointerDecoder<Decoded_D3D12_DESCRIPTOR_HEAP_DESC>* desc,
                                                     Decoded_GUID                                              riid,
                                                     HandlePointerDecoder<void*>*                              heap)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (desc != nullptr) &&
                    (heap != nullptr));

    auto replay_object = static_cast<ID3D12Device*>(replay_object_info->object);
    auto desc_pointer  = desc->GetPointer();

    // Create an equivalent but temporary dummy heap
    // This allows us to further validate GFXR, since playback will now use a heap located at a different address
    HRESULT               dummy_result = E_FAIL;
    ID3D12DescriptorHeap* dummy_heap   = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateDescriptorHeap(desc_pointer, IID_PPV_ARGS(&dummy_heap));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy descriptor heap");
        }
    }

    // Playback will use this heap
    auto replay_result =
        replay_object->CreateDescriptorHeap(desc_pointer, *riid.decoded_value, heap->GetHandlePointer());

    // Release the temporary dummy heap
    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_heap->Release();
        }
    }

    if (SUCCEEDED(replay_result) && (desc_pointer != nullptr))
    {
        auto heap_info              = std::make_unique<D3D12DescriptorHeapInfo>();
        heap_info->descriptor_type  = desc_pointer->Type;
        heap_info->descriptor_count = desc_pointer->NumDescriptors;

        auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
        if (device_info != nullptr)
        {
            heap_info->capture_increments = device_info->capture_increments;
            heap_info->replay_increments  = device_info->replay_increments;
        }

        heap_info->parent_id = replay_object_info->capture_id;
        SetExtraInfo(heap, std::move(heap_info));
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommittedResource(
    DxObjectInfo*                                        replay_object_info,
    HRESULT                                              original_result,
    StructPointerDecoder<Decoded_D3D12_HEAP_PROPERTIES>* pHeapProperties,
    D3D12_HEAP_FLAGS                                     HeapFlags,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>*   pDesc,
    D3D12_RESOURCE_STATES                                InitialResourceState,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*     pOptimizedClearValue,
    Decoded_GUID                                         riid,
    HandlePointerDecoder<void*>*                         resource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto replay_object           = static_cast<ID3D12Device*>(replay_object_info->object);
    auto heap_properties_pointer = pHeapProperties->GetPointer();

    auto desc_pointer = pDesc->GetPointer();

    auto clear_value_pointer = pOptimizedClearValue->GetPointer();

    // Create an equivalent but temporary dummy resource
    // This allows us to further validate GFXR, since playback will now use a resource located at a different address
    HRESULT         dummy_result   = E_FAIL;
    ID3D12Resource* dummy_resource = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateCommittedResource(heap_properties_pointer,
                                                              HeapFlags,
                                                              desc_pointer,
                                                              InitialResourceState,
                                                              clear_value_pointer,
                                                              IID_PPV_ARGS(&dummy_resource));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy committed resource");
        }
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(replay_object_info, pDesc, nullptr, InitialResourceState, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateCommittedResource(heap_properties_pointer,
                                                            HeapFlags,
                                                            desc_pointer,
                                                            InitialResourceState,
                                                            clear_value_pointer,
                                                            *riid.decoded_value,
                                                            resource);

    // Release the temporary dummy resource
    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_resource->Release();
        }
    }
    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, resource, InitialResourceState, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreatePlacedResource(
    DxObjectInfo*                                      replay_object_info,
    HRESULT                                            original_result,
    DxObjectInfo*                                      pHeap,
    UINT64                                             HeapOffset,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>* pDesc,
    D3D12_RESOURCE_STATES                              InitialState,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*   pOptimizedClearValue,
    Decoded_GUID                                       riid,
    HandlePointerDecoder<void*>*                       ppvResource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto        replay_object = static_cast<ID3D12Device*>(replay_object_info->object);
    ID3D12Heap* heap          = nullptr;
    if (pHeap != nullptr)
    {
        heap = static_cast<ID3D12Heap*>(pHeap->object);
    }

    // Playback will use this resource
    auto resource_id = *ppvResource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(replay_object_info, pDesc, nullptr, InitialState, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    auto heap_id     = pHeap->capture_id;
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    uint64_t aliasing_size =
        (aliasing_resource_sizes_.count(resource_id) > 0) ? aliasing_resource_sizes_[resource_id] : 0;
    auto replay_result = allocator->CreatePlacedResource(heap_id,
                                                         heap,
                                                         HeapOffset,
                                                         pDesc->GetPointer(),
                                                         InitialState,
                                                         pOptimizedClearValue->GetPointer(),
                                                         *riid.decoded_value,
                                                         ppvResource,
                                                         aliasing_size);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, ppvResource, InitialState, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateHeap(DxObjectInfo*                                  replay_object_info,
                                                   HRESULT                                        original_result,
                                                   StructPointerDecoder<Decoded_D3D12_HEAP_DESC>* pDesc,
                                                   Decoded_GUID                                   riid,
                                                   HandlePointerDecoder<void*>*                   ppvHeap)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) &&
                    (ppvHeap != nullptr) && (pDesc != nullptr));

    auto replay_object = static_cast<ID3D12Device*>(replay_object_info->object);
    auto heap_desc     = pDesc->GetPointer();

    HRESULT     dummy_result = E_FAIL;
    ID3D12Heap* dummy_heap   = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateHeap(heap_desc, IID_PPV_ARGS(&dummy_heap));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy heap");
        }
    }

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    auto capture_id  = *ppvHeap->GetPointer();
    GFXRECON_ASSERT(device_info != nullptr && allocator != nullptr);

    auto replay_result = allocator->CreateHeap(capture_id, heap_desc, *riid.decoded_value, ppvHeap->GetHandlePointer());

    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_heap->Release();
        }
    }

    if (SUCCEEDED(replay_result))
    {
        auto heap_info       = std::make_unique<D3D12HeapInfo>();
        heap_info->parent_id = replay_object_info->capture_id;
        SetExtraInfo(ppvHeap, std::move(heap_info));
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateHeap1(DxObjectInfo*                                  replay_object_info,
                                                    HRESULT                                        return_value,
                                                    StructPointerDecoder<Decoded_D3D12_HEAP_DESC>* pDesc,
                                                    DxObjectInfo*                                  pProtectedSession,
                                                    Decoded_GUID                                   riid,
                                                    HandlePointerDecoder<void*>*                   ppvHeap)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr) &&
                    (ppvHeap != nullptr));

    auto                            replay_object        = static_cast<ID3D12Device4*>(replay_object_info->object);
    auto                            heap_desc            = pDesc->GetPointer();
    ID3D12ProtectedResourceSession* in_pProtectedSession = nullptr;
    if (pProtectedSession != nullptr)
    {
        in_pProtectedSession = static_cast<ID3D12ProtectedResourceSession*>(pProtectedSession->object);
    }

    HRESULT      dummy_result = E_FAIL;
    ID3D12Heap1* dummy_heap   = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateHeap1(heap_desc, in_pProtectedSession, IID_PPV_ARGS(&dummy_heap));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy heap");
        }
    }

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    auto capture_id  = *ppvHeap->GetPointer();
    GFXRECON_ASSERT(device_info != nullptr && allocator != nullptr);

    auto replay_result = allocator->CreateHeap1(
        capture_id, heap_desc, in_pProtectedSession, *riid.decoded_value, ppvHeap->GetHandlePointer());

    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_heap->Release();
        }
    }

    if (SUCCEEDED(replay_result))
    {
        auto heap_info       = std::make_unique<D3D12HeapInfo>();
        heap_info->parent_id = replay_object_info->capture_id;
        SetExtraInfo(ppvHeap, std::move(heap_info));
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommittedResource1(
    DxObjectInfo*                                        replay_object_info,
    HRESULT                                              original_result,
    StructPointerDecoder<Decoded_D3D12_HEAP_PROPERTIES>* pHeapProperties,
    D3D12_HEAP_FLAGS                                     HeapFlags,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>*   pDesc,
    D3D12_RESOURCE_STATES                                InitialResourceState,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*     pOptimizedClearValue,
    DxObjectInfo*                                        protected_session_object_info,
    Decoded_GUID                                         riid,
    HandlePointerDecoder<void*>*                         resource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto replay_object = static_cast<ID3D12Device4*>(replay_object_info->object);

    ID3D12ProtectedResourceSession* protected_session = nullptr;
    if (protected_session_object_info != nullptr)
    {
        protected_session = static_cast<ID3D12ProtectedResourceSession*>(protected_session_object_info->object);
    }

    auto heap_properties_pointer = pHeapProperties->GetPointer();

    auto desc_pointer = pDesc->GetPointer();

    auto clear_value_pointer = pOptimizedClearValue->GetPointer();

    // Create an equivalent but temporary dummy resource
    // This allows us to further validate GFXR, since playback will now use a resource located at a different address
    HRESULT         dummy_result   = E_FAIL;
    ID3D12Resource* dummy_resource = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateCommittedResource1(heap_properties_pointer,
                                                               HeapFlags,
                                                               desc_pointer,
                                                               InitialResourceState,
                                                               clear_value_pointer,
                                                               protected_session,
                                                               IID_PPV_ARGS(&dummy_resource));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy committed resource");
        }
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(replay_object_info, pDesc, nullptr, InitialResourceState, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateCommittedResource1(heap_properties_pointer,
                                                             HeapFlags,
                                                             desc_pointer,
                                                             InitialResourceState,
                                                             clear_value_pointer,
                                                             protected_session,
                                                             *riid.decoded_value,
                                                             resource);

    // Release the temporary dummy resource
    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_resource->Release();
        }
    }
    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, resource, InitialResourceState, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreatePlacedResource1(
    DxObjectInfo*                                       replay_object_info,
    HRESULT                                             original_result,
    DxObjectInfo*                                       pHeap,
    UINT64                                              HeapOffset,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC1>* pDesc,
    D3D12_RESOURCE_STATES                               InitialState,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*    pOptimizedClearValue,
    Decoded_GUID                                        riid,
    HandlePointerDecoder<void*>*                        ppvResource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto        replay_object = static_cast<ID3D12Device8*>(replay_object_info->object);
    ID3D12Heap* heap          = nullptr;
    if (pHeap != nullptr)
    {
        heap = static_cast<ID3D12Heap*>(pHeap->object);
    }

    // Playback will use this resource
    auto resource_id = *ppvResource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(replay_object_info, nullptr, pDesc, InitialState, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    auto heap_id     = pHeap->capture_id;
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    uint64_t aliasing_size =
        (aliasing_resource_sizes_.count(resource_id) > 0) ? aliasing_resource_sizes_[resource_id] : 0;
    auto replay_result = allocator->CreatePlacedResource1(heap_id,
                                                          heap,
                                                          HeapOffset,
                                                          pDesc->GetPointer(),
                                                          InitialState,
                                                          pOptimizedClearValue->GetPointer(),
                                                          *riid.decoded_value,
                                                          ppvResource,
                                                          aliasing_size);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, ppvResource, InitialState, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommittedResource2(
    DxObjectInfo*                                        replay_object_info,
    HRESULT                                              original_result,
    StructPointerDecoder<Decoded_D3D12_HEAP_PROPERTIES>* pHeapProperties,
    D3D12_HEAP_FLAGS                                     HeapFlags,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC1>*  pDesc,
    D3D12_RESOURCE_STATES                                InitialResourceState,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*     pOptimizedClearValue,
    DxObjectInfo*                                        protected_session_object_info,
    Decoded_GUID                                         riid,
    HandlePointerDecoder<void*>*                         resource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto replay_object = static_cast<ID3D12Device8*>(replay_object_info->object);

    ID3D12ProtectedResourceSession* protected_session = nullptr;
    if (protected_session_object_info != nullptr)
    {
        protected_session = static_cast<ID3D12ProtectedResourceSession*>(protected_session_object_info->object);
    }

    auto heap_properties_pointer = pHeapProperties->GetPointer();

    auto desc_pointer = pDesc->GetPointer();

    auto clear_value_pointer = pOptimizedClearValue->GetPointer();

    // Create an equivalent but temporary dummy resource
    // This allows us to further validate GFXR, since playback will now use a resource located at a different address
    HRESULT         dummy_result   = E_FAIL;
    ID3D12Resource* dummy_resource = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateCommittedResource2(heap_properties_pointer,
                                                               HeapFlags,
                                                               desc_pointer,
                                                               InitialResourceState,
                                                               clear_value_pointer,
                                                               protected_session,
                                                               IID_PPV_ARGS(&dummy_resource));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy committed resource");
        }
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(replay_object_info, nullptr, pDesc, InitialResourceState, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateCommittedResource2(heap_properties_pointer,
                                                             HeapFlags,
                                                             desc_pointer,
                                                             InitialResourceState,
                                                             clear_value_pointer,
                                                             protected_session,
                                                             *riid.decoded_value,
                                                             resource);

    // Release the temporary dummy resource
    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_resource->Release();
        }
    }
    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, resource, InitialResourceState, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreatePlacedResource2(
    DxObjectInfo*                                       replay_object_info,
    HRESULT                                             original_result,
    DxObjectInfo*                                       pHeap,
    UINT64                                              HeapOffset,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC1>* pDesc,
    D3D12_BARRIER_LAYOUT                                InitialLayout,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*    pOptimizedClearValue,
    UINT32                                              NumCastableFormats,
    PointerDecoder<DXGI_FORMAT>*                        pCastableFormats,
    Decoded_GUID                                        riid,
    HandlePointerDecoder<void*>*                        ppvResource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto        replay_object = static_cast<ID3D12Device10*>(replay_object_info->object);
    ID3D12Heap* heap          = nullptr;
    if (pHeap != nullptr)
    {
        heap = static_cast<ID3D12Heap*>(pHeap->object);
    }

    // Playback will use this resource
    auto resource_id = *ppvResource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(
        replay_object_info, nullptr, pDesc, D3D12_RESOURCE_STATE_COMMON, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    auto heap_id     = pHeap->capture_id;
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    uint64_t aliasing_size =
        (aliasing_resource_sizes_.count(resource_id) > 0) ? aliasing_resource_sizes_[resource_id] : 0;
    auto replay_result = allocator->CreatePlacedResource2(heap_id,
                                                          heap,
                                                          HeapOffset,
                                                          pDesc->GetPointer(),
                                                          InitialLayout,
                                                          pOptimizedClearValue->GetPointer(),
                                                          NumCastableFormats,
                                                          pCastableFormats->GetPointer(),
                                                          *riid.decoded_value,
                                                          ppvResource,
                                                          aliasing_size);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, ppvResource, D3D12_RESOURCE_STATE_COMMON, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommittedResource3(
    DxObjectInfo*                                        replay_object_info,
    HRESULT                                              original_result,
    StructPointerDecoder<Decoded_D3D12_HEAP_PROPERTIES>* pHeapProperties,
    D3D12_HEAP_FLAGS                                     HeapFlags,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC1>*  pDesc,
    D3D12_BARRIER_LAYOUT                                 InitialLayout,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*     pOptimizedClearValue,
    DxObjectInfo*                                        protected_session_object_info,
    UINT32                                               NumCastableFormats,
    PointerDecoder<DXGI_FORMAT>*                         pCastableFormats,
    Decoded_GUID                                         riid,
    HandlePointerDecoder<void*>*                         resource)
{
    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (pDesc != nullptr));

    auto replay_object = static_cast<ID3D12Device10*>(replay_object_info->object);

    ID3D12ProtectedResourceSession* protected_session = nullptr;
    if (protected_session_object_info != nullptr)
    {
        protected_session = static_cast<ID3D12ProtectedResourceSession*>(protected_session_object_info->object);
    }

    auto heap_properties_pointer = pHeapProperties->GetPointer();

    auto desc_pointer = pDesc->GetPointer();

    auto clear_value_pointer = pOptimizedClearValue->GetPointer();

    // Create an equivalent but temporary dummy resource
    // This allows us to further validate GFXR, since playback will now use a resource located at a different address
    HRESULT         dummy_result   = E_FAIL;
    ID3D12Resource* dummy_resource = nullptr;
    if (options_.create_dummy_allocations)
    {
        dummy_result = replay_object->CreateCommittedResource3(heap_properties_pointer,
                                                               HeapFlags,
                                                               desc_pointer,
                                                               InitialLayout,
                                                               clear_value_pointer,
                                                               protected_session,
                                                               NumCastableFormats,
                                                               pCastableFormats->GetPointer(),
                                                               IID_PPV_ARGS(&dummy_resource));

        if (!SUCCEEDED(dummy_result))
        {
            GFXRECON_LOG_WARNING("Failed to create dummy committed resource");
        }
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(
        replay_object_info, nullptr, pDesc, D3D12_RESOURCE_STATE_COMMON, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateCommittedResource3(heap_properties_pointer,
                                                             HeapFlags,
                                                             desc_pointer,
                                                             InitialLayout,
                                                             clear_value_pointer,
                                                             protected_session,
                                                             NumCastableFormats,
                                                             pCastableFormats->GetPointer(),
                                                             *riid.decoded_value,
                                                             resource);

    // Release the temporary dummy resource
    if (options_.create_dummy_allocations)
    {
        if (SUCCEEDED(dummy_result))
        {
            dummy_resource->Release();
        }
    }

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(replay_object_info->capture_id, resource, D3D12_RESOURCE_STATE_COMMON, false);
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateFence(DxObjectInfo*                replay_object_info,
                                                    HRESULT                      original_result,
                                                    UINT64                       initial_value,
                                                    D3D12_FENCE_FLAGS            flags,
                                                    Decoded_GUID                 riid,
                                                    HandlePointerDecoder<void*>* fence)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (fence != nullptr));

    auto replay_object = static_cast<ID3D12Device*>(replay_object_info->object);

    auto replay_result =
        replay_object->CreateFence(initial_value, flags, *riid.decoded_value, fence->GetHandlePointer());

    if (SUCCEEDED(replay_result))
    {
        auto fence_info                 = std::make_unique<D3D12FenceInfo>();
        fence_info->parent_id           = replay_object_info->capture_id;
        fence_info->last_signaled_value = initial_value;

        SetExtraInfo(fence, std::move(fence_info));
    }

    return replay_result;
}

UINT Dx12ReplayConsumerBase::OverrideGetDescriptorHandleIncrementSize(DxObjectInfo*              replay_object_info,
                                                                      UINT                       original_result,
                                                                      D3D12_DESCRIPTOR_HEAP_TYPE descriptor_heap_type)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12Device*>(replay_object_info->object);
    auto replay_result = replay_object->GetDescriptorHandleIncrementSize(descriptor_heap_type);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    if (device_info != nullptr)
    {
        (*device_info->capture_increments)[descriptor_heap_type] = original_result;
        (*device_info->replay_increments)[descriptor_heap_type]  = replay_result;
    }

    return replay_result;
}

D3D12_CPU_DESCRIPTOR_HANDLE
Dx12ReplayConsumerBase::OverrideGetCPUDescriptorHandleForHeapStart(
    DxObjectInfo* replay_object_info, const Decoded_D3D12_CPU_DESCRIPTOR_HANDLE& original_result)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12DescriptorHeap*>(replay_object_info->object);

    auto replay_result = replay_object->GetCPUDescriptorHandleForHeapStart();

    auto heap_info = GetExtraInfo<D3D12DescriptorHeapInfo>(replay_object_info);
    if (heap_info != nullptr)
    {
        // Only initialize on the first call.
        if (heap_info->replay_cpu_addr_begin == kNullCpuAddress)
        {
            heap_info->replay_cpu_addr_begin = replay_result.ptr;
        }
    }

    return replay_result;
}

D3D12_GPU_DESCRIPTOR_HANDLE
Dx12ReplayConsumerBase::OverrideGetGPUDescriptorHandleForHeapStart(
    DxObjectInfo* replay_object_info, const Decoded_D3D12_GPU_DESCRIPTOR_HANDLE& original_result)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12DescriptorHeap*>(replay_object_info->object);

    auto replay_result = replay_object->GetGPUDescriptorHandleForHeapStart();

    auto heap_info = GetExtraInfo<D3D12DescriptorHeapInfo>(replay_object_info);
    if (heap_info != nullptr)
    {
        auto device_object = GetObjectInfo(heap_info->parent_id);
        assert(device_object != nullptr);
        auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
        if (device_info != nullptr)
        {
            heap_info->capture_increments = device_info->capture_increments;
            heap_info->replay_increments  = device_info->replay_increments;
        }

        if (((*heap_info->capture_increments)[heap_info->descriptor_type] == 0) &&
            ((*heap_info->replay_increments)[heap_info->descriptor_type] == 0))
        {
            if (device_object->object != nullptr)
            {
                auto replay_device_object = static_cast<ID3D12Device*>(device_object->object);
                auto replay_increment_size =
                    replay_device_object->GetDescriptorHandleIncrementSize(heap_info->descriptor_type);
                (*heap_info->capture_increments)[heap_info->descriptor_type] = replay_increment_size;
                (*heap_info->replay_increments)[heap_info->descriptor_type]  = replay_increment_size;
            }
            else
            {
                GFXRECON_LOG_WARNING_ONCE(
                    "Descriptor heap increment sizes not recorded for descriptor heap type %u, replay may fail.",
                    heap_info->descriptor_type);
            }
        }

        // Only initialize on the first call.
        if (heap_info->replay_gpu_addr_begin == kNullGpuAddress)
        {
            heap_info->capture_gpu_addr_begin = original_result.decoded_value->ptr;

            descriptor_map_.AddGpuDescriptorHeap(*original_result.decoded_value,
                                                 replay_result,
                                                 heap_info->descriptor_type,
                                                 heap_info->descriptor_count,
                                                 heap_info->capture_increments,
                                                 heap_info->replay_increments);

            if (resource_value_mapper_ != nullptr)
            {
                resource_value_mapper_->AddGpuDescriptorHeap(*original_result.decoded_value,
                                                             replay_result,
                                                             heap_info->descriptor_type,
                                                             heap_info->descriptor_count,
                                                             heap_info->capture_increments,
                                                             heap_info->replay_increments);
            }

            heap_info->replay_gpu_addr_begin = replay_result.ptr;
        }
    }

    return replay_result;
}

D3D12_GPU_VIRTUAL_ADDRESS
Dx12ReplayConsumerBase::OverrideGetGpuVirtualAddress(DxObjectInfo*             replay_object_info,
                                                     D3D12_GPU_VIRTUAL_ADDRESS original_result)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12Resource*>(replay_object_info->object);

    auto replay_result = replay_object->GetGPUVirtualAddress();

    if ((original_result != 0) && (replay_result != 0))
    {
        if (replay_object_info->extra_info == nullptr)
        {
            // Create resource info record on first use.
            replay_object_info->extra_info = std::make_unique<D3D12ResourceInfo>();
        }

        auto resource_info = GetExtraInfo<D3D12ResourceInfo>(replay_object_info);

        // Only initialize on the first call.
        if (resource_info->capture_address_ == 0)
        {
            resource_info->capture_address_ = original_result;
            resource_info->replay_address_  = replay_result;

            UINT64 desc_width = 0;
            auto   desc       = replay_object->GetDesc();

            // Use original buffer size firstly if available
            auto resource_iter = resource_buffer_widths_.find(replay_object_info->capture_id);
            if (resource_iter != resource_buffer_widths_.end())
            {
                desc_width = resource_iter->second;
            }
            else
            {
                desc_width = desc.Width;
            }

            gpu_va_map_.Add(replay_object_info->capture_id, original_result, desc_width, replay_result);

            if (resource_value_mapper_ != nullptr)
            {
                resource_value_mapper_->AddResourceGpuVa(
                    replay_object_info->capture_id, replay_result, desc_width, original_result);
            }

            if (((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ==
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
                ((desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) ==
                 D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE))
            {
                auto accel_struct_builder = GetAccelerationStructureBuilder(replay_object_info);
                if (support_memory_allocator_ && (accel_struct_builder != nullptr))
                {
                    accel_struct_builder->SetAccelerationStructureSize(replay_result, original_result, desc.Width);
                }
            }
        }
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreatePipelineLibrary(DxObjectInfo*                replay_object_info,
                                                              HRESULT                      original_result,
                                                              PointerDecoder<uint8_t>*     library_blob,
                                                              SIZE_T                       blob_length,
                                                              Decoded_GUID                 riid,
                                                              HandlePointerDecoder<void*>* library)
{
    // The capture layer can skip this call and return an error code to make the application think that the library is
    // invalid and must be recreated.  Replay will also skip the call if it was intentionally failed by the capture
    // layer.
    if (original_result == D3D12_ERROR_DRIVER_VERSION_MISMATCH)
    {
        return original_result;
    }
    else
    {
        assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) &&
               (library_blob != nullptr) && (library != nullptr));

        auto replay_object = static_cast<ID3D12Device1*>(replay_object_info->object);
        auto replay_result = replay_object->CreatePipelineLibrary(
            library_blob->GetPointer(), blob_length, *riid.decoded_value, library->GetHandlePointer());

        if (SUCCEEDED(replay_result))
        {
            auto library_info = std::make_unique<D3D12PipelineLibraryInfo>();

            SetExtraInfo(library, std::move(library_info));
        }

        return replay_result;
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideSetResidencyPriority(DxObjectInfo*                          replay_object_info,
                                                             HRESULT                                original_result,
                                                             UINT                                   NumObjects,
                                                             HandlePointerDecoder<ID3D12Pageable*>* ppObjects,
                                                             PointerDecoder<D3D12_RESIDENCY_PRIORITY>* pPriorities)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (ppObjects != nullptr) &&
           (pPriorities != nullptr));

    auto replay_object = static_cast<ID3D12Device3*>(replay_object_info->object);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(replay_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->SetResidencyPriority(NumObjects, ppObjects, pPriorities->GetPointer());

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideEnqueueMakeResident(DxObjectInfo*                          replay_object_info,
                                                            HRESULT                                original_result,
                                                            D3D12_RESIDENCY_FLAGS                  flags,
                                                            UINT                                   num_objects,
                                                            HandlePointerDecoder<ID3D12Pageable*>* objects,
                                                            DxObjectInfo*                          fence_info,
                                                            UINT64                                 fence_value)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (objects != nullptr));

    auto         replay_object = static_cast<ID3D12Device3*>(replay_object_info->object);
    ID3D12Fence* fence         = nullptr;

    if (fence_info != nullptr)
    {
        fence = static_cast<ID3D12Fence*>(fence_info->object);
    }

    auto replay_result =
        replay_object->EnqueueMakeResident(flags, num_objects, objects->GetHandlePointer(), fence, fence_value);

    if (SUCCEEDED(replay_result))
    {
        ProcessFenceSignal(fence_info, fence_value);
    }

    return replay_result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideOpenExistingHeapFromAddress(DxObjectInfo*                replay_object_info,
                                                            HRESULT                      original_result,
                                                            uint64_t                     allocation_id,
                                                            Decoded_GUID                 riid,
                                                            HandlePointerDecoder<void*>* heap)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (heap != nullptr));

    HRESULT result        = E_FAIL;
    auto    replay_object = static_cast<ID3D12Device3*>(replay_object_info->object);

    const auto& entry = heap_allocations_.find(allocation_id);
    if (entry != heap_allocations_.end())
    {
        assert(entry->second != nullptr);

        result =
            replay_object->OpenExistingHeapFromAddress(entry->second, *riid.decoded_value, heap->GetHandlePointer());

        if (SUCCEEDED(result))
        {
            // Transfer the allocation to the heap info record.
            auto heap_info                 = std::make_unique<D3D12HeapInfo>();
            heap_info->external_allocation = entry->second;

            SetExtraInfo(heap, std::move(heap_info));
        }
        else
        {
            // The allocation won't be used.
            VirtualFree(entry->second, 0, MEM_RELEASE);
        }

        heap_allocations_.erase(entry);
    }
    else
    {
        GFXRECON_LOG_ERROR("No heap allocation has been created for ID3D12Device3::OpenExistingHeapFromAddress "
                           "allocation ID = %" PRIu64,
                           allocation_id);
    }

    return result;
}

HRESULT Dx12ReplayConsumerBase::OverrideOpenExistingHeapFromFileMapping(DxObjectInfo*                replay_object_info,
                                                                        HRESULT                      original_result,
                                                                        uint64_t                     allocation_id,
                                                                        Decoded_GUID                 riid,
                                                                        HandlePointerDecoder<void*>* heap)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (heap != nullptr));

    HRESULT result        = E_FAIL;
    auto    replay_object = static_cast<ID3D12Device3*>(replay_object_info->object);

    const auto& entry = heap_allocations_.find(allocation_id);
    if ((entry != heap_allocations_.end()) && (entry->second != nullptr))
    {
        MEMORY_BASIC_INFORMATION info{};

        auto query_result = VirtualQuery(entry->second, &info, sizeof(info));
        if (query_result == 0)
        {
            GFXRECON_LOG_ERROR("Failed to retrieve memory information for heap_allocations_ specified to "
                               "ID3D12Device3::OpenExistingHeapFromFileMapping (error = %d)",
                               GetLastError());
            return E_FAIL;
        }

        DWORD  map_size_high = static_cast<DWORD>(static_cast<uint64_t>(info.RegionSize) >> 32);
        DWORD  map_size_low  = static_cast<DWORD>(static_cast<uint64_t>(info.RegionSize) & 0xFFFFFFFF);
        HANDLE handle        = CreateFileMapping(INVALID_HANDLE_VALUE,
                                          nullptr,
                                          PAGE_READWRITE,
                                          map_size_high,
                                          map_size_low,
                                          TEXT("OpenExistingHeapFromFileMapping"));
        if (handle == nullptr)
        {
            GFXRECON_LOG_ERROR("Failed to create file mapping for handle specified to "
                               "ID3D12Device3::OpenExistingHeapFromFileMapping (error = %d)",
                               GetLastError());
            return E_FAIL;
        }

        result = replay_object->OpenExistingHeapFromFileMapping(handle, *riid.decoded_value, heap->GetHandlePointer());

        if (SUCCEEDED(result))
        {
            // Transfer the allocation to the heap info record.
            auto heap_info                 = std::make_unique<D3D12HeapInfo>();
            heap_info->external_allocation = entry->second;
            heap_info->external_handle     = handle;

            SetExtraInfo(heap, std::move(heap_info));
        }
        else
        {
            // The allocation won't be used.
            VirtualFree(entry->second, 0, MEM_RELEASE);
            CloseHandle(handle);
        }

        heap_allocations_.erase(entry);
    }
    else
    {
        GFXRECON_LOG_ERROR("No heap allocation has been created for ID3D12Device3::OpenExistingHeapFromFileMapping "
                           "allocation ID = %" PRIu64,
                           allocation_id);
    }

    return result;
}

HRESULT Dx12ReplayConsumerBase::OverrideOpenExistingHeapFromAddress1(DxObjectInfo*                replay_object_info,
                                                                     HRESULT                      original_result,
                                                                     uint64_t                     allocation_id,
                                                                     SIZE_T                       size,
                                                                     Decoded_GUID                 riid,
                                                                     HandlePointerDecoder<void*>* heap)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (heap != nullptr));

    HRESULT result        = E_FAIL;
    auto    replay_object = static_cast<ID3D12Device13*>(replay_object_info->object);

    const auto& entry = heap_allocations_.find(allocation_id);
    if (entry != heap_allocations_.end())
    {
        assert(entry->second != nullptr);

        result = replay_object->OpenExistingHeapFromAddress1(
            entry->second, size, *riid.decoded_value, heap->GetHandlePointer());

        if (SUCCEEDED(result))
        {
            // Transfer the allocation to the heap info record.
            auto heap_info                 = std::make_unique<D3D12HeapInfo>();
            heap_info->external_allocation = entry->second;

            SetExtraInfo(heap, std::move(heap_info));
        }
        else
        {
            // The allocation won't be used.
            VirtualFree(entry->second, 0, MEM_RELEASE);
        }

        heap_allocations_.erase(entry);
    }
    else
    {
        GFXRECON_LOG_ERROR("No heap allocation has been created for ID3D12Device13::OpenExistingHeapFromAddress1 "
                           "allocation ID = %" PRIu64,
                           allocation_id);
    }

    return result;
}

HRESULT Dx12ReplayConsumerBase::OverrideResourceMap(DxObjectInfo*                              replay_object_info,
                                                    HRESULT                                    original_result,
                                                    UINT                                       subresource,
                                                    StructPointerDecoder<Decoded_D3D12_RANGE>* read_range,
                                                    PointerDecoder<uint64_t, void*>*           data)
{
    // This function contains handling for two cases:
    // 1. data->GetOutputPointer() != null
    // 2. data->GetOutputPointer() == null
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (read_range != nullptr) &&
           (data != nullptr));

    auto id_pointer    = data->GetPointer();
    auto data_pointer  = data->GetOutputPointer();
    auto replay_object = static_cast<ID3D12Resource*>(replay_object_info->object);

    auto result = replay_object->Map(subresource, read_range->GetPointer(), data_pointer);
    if (data_pointer != nullptr)
    {
        // Handle first case, when data_pointer != null (like we've always done):
        if (SUCCEEDED(result) && (id_pointer != nullptr) && (*data_pointer != nullptr))
        {
            if (replay_object_info->extra_info == nullptr)
            {
                // Create resource info record on first use.
                replay_object_info->extra_info = std::make_unique<D3D12ResourceInfo>();
            }

            auto  resource_info   = GetExtraInfo<D3D12ResourceInfo>(replay_object_info);
            auto& memory_info     = resource_info->mapped_memory_info[subresource];
            memory_info.memory_id = *id_pointer;
            ++(memory_info.count);

            MappedMemoryEntry memory_entry = { *data_pointer, replay_object_info->capture_id, 0 };
            auto              entry        = mapped_memory_.emplace(std::make_pair(*id_pointer, memory_entry));

            ++(entry.first->second.ref_count);
        }
    }
    else
    {
        // Handle second case, when data_pointer == null
        //
        // Quote: "A null pointer is valid and is useful to cache a CPU virtual address range for methods like
        // WriteToSubresource."
        //
        // Source: https://docs.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12resource-map
        if (SUCCEEDED(result) && (id_pointer == nullptr))
        {
            if (replay_object_info->extra_info == nullptr)
            {
                // Create resource info record on first use.
                replay_object_info->extra_info = std::make_unique<D3D12ResourceInfo>();
            }
        }
    }

    return result;
}

void Dx12ReplayConsumerBase::OverrideResourceUnmap(DxObjectInfo*                              replay_object_info,
                                                   UINT                                       subresource,
                                                   StructPointerDecoder<Decoded_D3D12_RANGE>* written_range)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (written_range != nullptr));

    auto replay_object = static_cast<ID3D12Resource*>(replay_object_info->object);

    auto resource_info = GetExtraInfo<D3D12ResourceInfo>(replay_object_info);
    if (resource_info != nullptr)
    {
        auto entry = resource_info->mapped_memory_info.find(subresource);
        if (entry != resource_info->mapped_memory_info.end())
        {
            auto& memory_info = entry->second;

            GFXRECON_ASSERT(memory_info.count > 0);

            --(memory_info.count);
            auto map_entry = mapped_memory_.find(memory_info.memory_id);
            if (map_entry != mapped_memory_.end())
            {
                GFXRECON_ASSERT(map_entry->second.ref_count > 0);
                --(map_entry->second.ref_count);
            }
            else
            {
                GFXRECON_LOG_ERROR("Mapped memory ID %" PRIu64 " not found in mapped_memory_ map during unmap.",
                                   memory_info.memory_id);
            }

            if (memory_info.count == 0)
            {
                resource_info->mapped_memory_info.erase(entry);
                if (map_entry->second.ref_count == 0)
                {
                    mapped_memory_.erase(map_entry);
                }
            }
        }
    }

    replay_object->Unmap(subresource, written_range->GetPointer());
}

HRESULT
Dx12ReplayConsumerBase::OverrideWriteToSubresource(DxObjectInfo*                            replay_object_info,
                                                   HRESULT                                  original_result,
                                                   UINT                                     dst_subresource,
                                                   StructPointerDecoder<Decoded_D3D12_BOX>* dst_box,
                                                   void*                                    src_data,
                                                   UINT                                     src_row_pitch,
                                                   UINT                                     src_depth_pitch)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12Resource*>(replay_object_info->object);

    HRESULT result = E_FAIL;
    if (dst_box != nullptr)
    {
        result = replay_object->WriteToSubresource(
            dst_subresource, dst_box->GetPointer(), src_data, src_row_pitch, src_depth_pitch);
    }

    return result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideReadFromSubresource(DxObjectInfo*                            replay_object_info,
                                                    HRESULT                                  original_result,
                                                    uint64_t                                 dst_data,
                                                    UINT                                     dst_row_pitch,
                                                    UINT                                     dst_depth_pitch,
                                                    UINT                                     src_subresource,
                                                    StructPointerDecoder<Decoded_D3D12_BOX>* src_box)
{
    GFXRECON_UNREFERENCED_PARAMETER(replay_object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(dst_data);
    GFXRECON_UNREFERENCED_PARAMETER(dst_row_pitch);
    GFXRECON_UNREFERENCED_PARAMETER(dst_depth_pitch);
    GFXRECON_UNREFERENCED_PARAMETER(src_subresource);
    GFXRECON_UNREFERENCED_PARAMETER(src_box);

    // TODO: Implement function
    GFXRECON_LOG_WARNING("Calling unsupported function ID3D12Resource::ReadFromSubresource");
    return E_NOTIMPL;
}

HRESULT
Dx12ReplayConsumerBase::OverrideGetApplicationDesc(DxObjectInfo* state_object_database_object_info,
                                                   HRESULT       original_result,
                                                   uint64_t      callback_func,
                                                   uint64_t      context)

{
    GFXRECON_UNREFERENCED_PARAMETER(state_object_database_object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(callback_func);
    GFXRECON_UNREFERENCED_PARAMETER(context);

    // TODO: Implement function
    GFXRECON_LOG_WARNING("Calling unsupported function ID3D12StateObjectDatabase::GetApplicationDesc");
    return E_NOTIMPL;
}

HRESULT
Dx12ReplayConsumerBase::OverrideFindPipelineStateDesc(DxObjectInfo*            state_object_database_object_info,
                                                      HRESULT                  original_result,
                                                      PointerDecoder<uint8_t>* key,
                                                      UINT                     key_size,
                                                      uint64_t                 callback_func,
                                                      uint64_t                 context)
{
    GFXRECON_UNREFERENCED_PARAMETER(state_object_database_object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(key);
    GFXRECON_UNREFERENCED_PARAMETER(key_size);
    GFXRECON_UNREFERENCED_PARAMETER(callback_func);
    GFXRECON_UNREFERENCED_PARAMETER(context);

    // TODO: Implement function
    GFXRECON_LOG_WARNING("Calling unsupported function ID3D12StateObjectDatabase::FindPipelineStateDesc");
    return E_NOTIMPL;
}

HRESULT
Dx12ReplayConsumerBase::OverrideFindStateObjectDesc(DxObjectInfo*            state_object_database_object_info,
                                                    HRESULT                  original_result,
                                                    PointerDecoder<uint8_t>* key,
                                                    UINT                     key_size,
                                                    uint64_t                 callback_func,
                                                    uint64_t                 context)
{
    GFXRECON_UNREFERENCED_PARAMETER(state_object_database_object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(key);
    GFXRECON_UNREFERENCED_PARAMETER(key_size);
    GFXRECON_UNREFERENCED_PARAMETER(callback_func);
    GFXRECON_UNREFERENCED_PARAMETER(context);

    // TODO: Implement function
    GFXRECON_LOG_WARNING("Calling unsupported function ID3D12StateObjectDatabase::FindStateObjectDesc");
    return E_NOTIMPL;
}

void Dx12ReplayConsumerBase::OverrideExecuteCommandLists(DxObjectInfo*                             replay_object_info,
                                                         UINT                                      num_command_lists,
                                                         HandlePointerDecoder<ID3D12CommandList*>* command_lists)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (command_lists != nullptr));

    auto replay_object = static_cast<ID3D12CommandQueue*>(replay_object_info->object);

    bool needs_mapping = false;
    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PreProcessExecuteCommandLists(
            replay_object_info, num_command_lists, command_lists, needs_mapping);
    }

    // Add a command queue signal and CPU wait after command list execution.
    bool do_sync_after_execute = options_.sync_queue_submissions && !command_lists->IsNull() && !needs_mapping;

    // TODO: Determine why a sync is required after executing commands lists that contain DispatchRays or
    // BuildRayTracingAccelerationStructures.
    // Check if the command list requires sync after mapping.
    // If resource value mapping is needed, it will sync after command lists execution, so we don't need to add an
    // extra sync here.
    if ((!needs_mapping) && (resource_value_mapper_ != nullptr))
    {
        for (UINT i = 0; (i < num_command_lists) && !do_sync_after_execute; ++i)
        {
            auto command_list_extra_info =
                GetExtraInfo<D3D12CommandListInfo>(GetObjectInfo(command_lists->GetPointer()[i]));
            do_sync_after_execute = do_sync_after_execute || command_list_extra_info->requires_sync_after_execute;
        }
    }

    bool is_complete = false;
    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        is_complete = dump_resources_->ExecuteCommandLists(replay_object_info,
                                                           num_command_lists,
                                                           command_lists,
                                                           GetCurrentBlockIndex(),
                                                           needs_mapping,
                                                           options_.capture_filename);
    }
    if (!is_complete)
    {
        replay_object->ExecuteCommandLists(num_command_lists, command_lists->GetHandlePointer());
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessExecuteCommandLists(
            replay_object_info, num_command_lists, command_lists, needs_mapping);
    }

    auto accel_struct_builder = GetAccelerationStructureBuilder(replay_object_info);
    if (support_memory_allocator_ && (accel_struct_builder != nullptr))
    {
        accel_struct_builder->PostExecuteCommandLists(
            replay_object, replay_object_info->capture_id, num_command_lists, command_lists->GetPointer());
    }

    if (do_sync_after_execute)
    {
        auto command_queue_info = GetExtraInfo<D3D12CommandQueueInfo>(replay_object_info);
        if (command_queue_info != nullptr)
        {
            auto sync_event = command_queue_info->sync_event;
            if (sync_event != nullptr)
            {
                auto& sync_fence = command_queue_info->sync_fence;

                replay_object->Signal(sync_fence, ++command_queue_info->sync_value);

                if (command_queue_info->pending_events.empty())
                {
                    // There are no outstanding waits on the queue, so the event can be waited on immediately.
                    WaitForCommandListExecution(command_queue_info, command_queue_info->sync_value);
                }
                else
                {
                    // There are outstanding waits on the queue.  The sync signal won't be processed until the
                    // outstanding waits are signaled, so the sync signal will be added to the pending operation queue.
                    command_queue_info->pending_events.push_back(CreateWaitForCommandListExecutionQueueSyncEvent(
                        command_queue_info, command_queue_info->sync_value));
                }
            }
            else
            {
                GFXRECON_LOG_ERROR("Failed to create synchronization event object for the replay --sync option");
            }
        }
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideCommandQueueSignal(DxObjectInfo* replay_object_info,
                                                           HRESULT       original_result,
                                                           DxObjectInfo* fence_info,
                                                           UINT64        value)
{
    if (FAILED(original_result))
    {
        // Skip fence operations that failed at capture, in case they succeed on replay.
        GFXRECON_LOG_WARNING("Ignoring ID3D12CommandQueue::Signal operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto         replay_object = static_cast<ID3D12CommandQueue*>(replay_object_info->object);
    ID3D12Fence* fence         = nullptr;

    if (fence_info != nullptr)
    {
        fence = static_cast<ID3D12Fence*>(fence_info->object);
    }

    auto replay_result = replay_object->Signal(fence, value);

    if (SUCCEEDED(replay_result))
    {
        ProcessQueueSignal(replay_object_info, fence_info, value);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCommandQueueWait(DxObjectInfo* replay_object_info,
                                                         HRESULT       original_result,
                                                         DxObjectInfo* fence_info,
                                                         UINT64        value)
{
    if (FAILED(original_result))
    {
        // Skip fence operations that failed at capture, in case they succeed on replay.
        GFXRECON_LOG_WARNING("Ignoring ID3D12CommandQueue::Wait operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto         replay_object = static_cast<ID3D12CommandQueue*>(replay_object_info->object);
    ID3D12Fence* fence         = nullptr;

    if (fence_info != nullptr)
    {
        fence = static_cast<ID3D12Fence*>(fence_info->object);

        auto fence_extra_info = GetExtraInfo<D3D12FenceInfo>(fence_info);
        if (arm_features_->IsOutgoingSharedFence(fence_info->capture_id) && (fence_extra_info != nullptr) &&
            (fence_extra_info->last_signaled_value < value) && (fence != nullptr) &&
            (fence->GetCompletedValue() < value))
        {
            HRESULT signal_result = graphics::dx12::WaitForQueue(replay_object);
            if (SUCCEEDED(signal_result))
            {
                signal_result = fence->Signal(value);
            }
            if (FAILED(signal_result))
            {
                GFXRECON_LOG_ERROR("ID3D12CommandQueue::Wait: failed to emulate shared fence %" PRIu64
                                   " signal value %" PRIu64 " (%s).",
                                   fence_info->capture_id,
                                   value,
                                   enumutil::GetResultValueString(signal_result).c_str());
                return signal_result;
            }

            ProcessFenceSignal(fence_info, value);
        }
    }

    auto replay_result = replay_object->Wait(fence, value);

    if (SUCCEEDED(replay_result))
    {
        ProcessQueueWait(replay_object_info, fence_info, value);
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::OverrideUpdateTileMappings(
    DxObjectInfo*                                                  replay_object_info,
    format::HandleId                                               pResource_handle,
    UINT                                                           NumResourceRegions,
    StructPointerDecoder<Decoded_D3D12_TILED_RESOURCE_COORDINATE>* pResourceRegionStartCoordinates,
    StructPointerDecoder<Decoded_D3D12_TILE_REGION_SIZE>*          pResourceRegionSizes,
    format::HandleId                                               pHeap_handle,
    UINT                                                           NumRanges,
    PointerDecoder<D3D12_TILE_RANGE_FLAGS>*                        pRangeFlags,
    PointerDecoder<UINT>*                                          pHeapRangeStartOffsets,
    PointerDecoder<UINT>*                                          pRangeTileCounts,
    D3D12_TILE_MAPPING_FLAGS                                       Flags)
{
    auto in_pResource = GetObjectInfo(pResource_handle);
    auto in_pHeap     = GetObjectInfo(pHeap_handle);

    auto        pResource = static_cast<ID3D12Resource*>(in_pResource->object);
    ID3D12Heap* pHeap     = nullptr;
    if (in_pHeap != nullptr)
    {
        pHeap = static_cast<ID3D12Heap*>(in_pHeap->object);
    }

    auto pQueue             = reinterpret_cast<ID3D12CommandQueue*>(replay_object_info->object);
    auto command_queue_info = GetExtraInfo<D3D12CommandQueueInfo>(replay_object_info);
    assert(command_queue_info != nullptr);
    auto device_object = GetObjectInfo(command_queue_info->parent_id);
    assert(device_object != nullptr);
    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
    assert(device_info != nullptr);
    auto allocator = device_info->allocator.get();
    assert(allocator != nullptr);

    allocator->UpdateTileMappings(pQueue,
                                  pResource_handle,
                                  pHeap_handle,
                                  pResource,
                                  NumResourceRegions,
                                  pResourceRegionStartCoordinates->GetPointer(),
                                  pResourceRegionSizes->GetPointer(),
                                  pHeap,
                                  NumRanges,
                                  pRangeFlags->GetPointer(),
                                  pHeapRangeStartOffsets->GetPointer(),
                                  pRangeTileCounts->GetPointer(),
                                  Flags);
}

void Dx12ReplayConsumerBase::OverrideCopyTileMappings(
    DxObjectInfo*                                                  replay_object_info,
    format::HandleId                                               in_pDstResource,
    StructPointerDecoder<Decoded_D3D12_TILED_RESOURCE_COORDINATE>* pDstRegionStartCoordinate,
    format::HandleId                                               in_pSrcResource,
    StructPointerDecoder<Decoded_D3D12_TILED_RESOURCE_COORDINATE>* pSrcRegionStartCoordinate,
    StructPointerDecoder<Decoded_D3D12_TILE_REGION_SIZE>*          pRegionSize,
    D3D12_TILE_MAPPING_FLAGS                                       Flags)
{
    auto dst_resource_info = GetObjectInfo(in_pDstResource);
    auto src_resource_info = GetObjectInfo(in_pSrcResource);

    auto pDstResource       = static_cast<ID3D12Resource*>(dst_resource_info->object);
    auto pSrcResource       = static_cast<ID3D12Resource*>(src_resource_info->object);
    auto pQueue             = reinterpret_cast<ID3D12CommandQueue*>(replay_object_info->object);
    auto command_queue_info = GetExtraInfo<D3D12CommandQueueInfo>(replay_object_info);
    assert(command_queue_info != nullptr);
    auto device_object = GetObjectInfo(command_queue_info->parent_id);
    assert(device_object != nullptr);
    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
    assert(device_info != nullptr);
    auto allocator = device_info->allocator.get();
    assert(allocator != nullptr);

    allocator->CopyTileMappings(pQueue,
                                in_pDstResource,
                                pDstResource,
                                in_pSrcResource,
                                pSrcResource,
                                pDstRegionStartCoordinate->GetPointer(),
                                pSrcRegionStartCoordinate->GetPointer(),
                                pRegionSize->GetPointer(),
                                Flags);
}

void Dx12ReplayConsumerBase::OverrideCopyTiles(
    DxObjectInfo*                                                  replay_object_info,
    format::HandleId                                               in_pResource,
    StructPointerDecoder<Decoded_D3D12_TILED_RESOURCE_COORDINATE>* pTileRegionStartCoordinate,
    StructPointerDecoder<Decoded_D3D12_TILE_REGION_SIZE>*          pTileRegionSize,
    format::HandleId                                               in_pBuffer,
    UINT64                                                         buffer_start_offset_in_bytes,
    D3D12_TILE_COPY_FLAGS                                          Flags)
{
    auto resource_info = GetObjectInfo(in_pResource);
    auto buffer_info   = GetObjectInfo(in_pBuffer);

    auto pResource         = static_cast<ID3D12Resource*>(resource_info->object);
    auto pBuffer           = static_cast<ID3D12Resource*>(buffer_info->object);
    auto pList             = reinterpret_cast<ID3D12GraphicsCommandList*>(replay_object_info->object);
    auto command_list_info = GetExtraInfo<D3D12CommandListInfo>(replay_object_info);
    assert(command_list_info != nullptr);
    auto device_object = GetObjectInfo(command_list_info->parent_id);
    assert(device_object != nullptr);
    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
    assert(device_info != nullptr);
    auto allocator = device_info->allocator.get();
    assert(allocator != nullptr);

    allocator->CopyTiles(pList,
                         in_pResource,
                         pResource,
                         pTileRegionStartCoordinate->GetPointer(),
                         pTileRegionSize->GetPointer(),
                         in_pBuffer,
                         pBuffer,
                         buffer_start_offset_in_bytes,
                         Flags);
}

UINT64 Dx12ReplayConsumerBase::OverrideGetCompletedValue(DxObjectInfo* replay_object_info, UINT64 original_result)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12Fence*>(replay_object_info->object);
    auto replay_result = replay_object->GetCompletedValue();

    auto fence_info = GetExtraInfo<D3D12FenceInfo>(replay_object_info);
    if (fence_info != nullptr)
    {
        if (original_result > replay_result)
        {
            auto event_handle = GetEventObject(kInternalEventId, true);
            if (event_handle != nullptr)
            {
                replay_object->SetEventOnCompletion(original_result, event_handle);
                if (original_result <= fence_info->last_signaled_value)
                {
                    // The value has already been signaled, so wait operations can be processed immediately.
                    WaitForFenceEvent(replay_object_info->capture_id, event_handle);
                }
                else
                {
                    // The value has not been signaled, so process the wait operation when the value is signaled.
                    auto& waiting_objects = fence_info->waiting_objects[original_result];
                    waiting_objects.wait_events.push_back(event_handle);
                }
            }
        }
    }

    return original_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideSetEventOnCompletion(DxObjectInfo* replay_object_info,
                                                             HRESULT       original_result,
                                                             UINT64        value,
                                                             uint64_t      event_id)
{
    if (FAILED(original_result))
    {
        // Skip fence operations that failed at capture, in case they succeed on replay.
        GFXRECON_LOG_WARNING(
            "Ignoring ID3D12Fence::SetEventOnCompletion operation that failed at capture with result %s",
            enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto   replay_object = static_cast<ID3D12Fence*>(replay_object_info->object);
    HANDLE event_object  = GetEventObject(event_id, true);

    auto replay_result = replay_object->SetEventOnCompletion(value, event_object);

    if (SUCCEEDED(replay_result) && (event_object != nullptr))
    {
        auto fence_info = GetExtraInfo<D3D12FenceInfo>(replay_object_info);
        if (fence_info != nullptr)
        {
            if (value <= fence_info->last_signaled_value)
            {
                // The value has already been signaled, so wait operations can be processed immediately.
                WaitForFenceEvent(replay_object_info->capture_id, event_object);
            }
            else
            {
                // The value has not been signaled, so process the wait operation when the value is signaled.
                auto& waiting_objects = fence_info->waiting_objects[value];
                waiting_objects.wait_events.push_back(event_object);
            }
        }
    }

    return replay_result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideFenceSignal(DxObjectInfo* replay_object_info, HRESULT original_result, UINT64 value)
{
    if (FAILED(original_result))
    {
        // Skip fence operations that failed at capture, in case they succeed on replay.
        GFXRECON_LOG_WARNING("Ignoring ID3D12Fence::Signal operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    auto replay_object = static_cast<ID3D12Fence*>(replay_object_info->object);
    auto replay_result = replay_object->Signal(value);

    if (SUCCEEDED(replay_result))
    {
        ProcessFenceSignal(replay_object_info, value);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideGetBuffer(DxObjectInfo*                replay_object_info,
                                                  HRESULT                      original_result,
                                                  UINT                         buffer,
                                                  Decoded_GUID                 riid,
                                                  HandlePointerDecoder<void*>* surface)
{
    if (FAILED(original_result))
    {
        GFXRECON_LOG_WARNING("Ignoring IDXGISwapChain::GetBuffer operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (surface != nullptr));

    auto swapchain_info    = GetExtraInfo<DxgiSwapchainInfo>(replay_object_info);
    auto virtual_swapchain = (swapchain_info != nullptr) ? swapchain_info->virtual_swapchain.get()
                                                         : static_cast<Dx12VirtualSwapchain*>(nullptr);

    HRESULT replay_result = E_FAIL;
    if (virtual_swapchain != nullptr)
    {
        replay_result = virtual_swapchain->GetBuffer(buffer, *riid.decoded_value, surface->GetHandlePointer());
    }
    else
    {
        auto replay_object = static_cast<IDXGISwapChain*>(replay_object_info->object);
        replay_result      = replay_object->GetBuffer(buffer, *riid.decoded_value, surface->GetHandlePointer());
    }

    if (SUCCEEDED(replay_result) && !surface->IsNull())
    {
        if (swapchain_info != nullptr)
        {
            GFXRECON_ASSERT(buffer < swapchain_info->image_ids.size());
            if (swapchain_info->image_ids[buffer] == format::kNullHandleId)
            {
                auto object_info = static_cast<DxObjectInfo*>(surface->GetConsumerData(0));

                // Ensure that the retrieved buffer is a D3D12 resource prior to casting to ID3D12Resource.
                const auto& buffer_iid = *riid.decoded_value;
                if (IsEqualIID(buffer_iid, __uuidof(ID3D12Resource)) ||
                    IsEqualIID(buffer_iid, __uuidof(ID3D12Resource1)) ||
                    IsEqualIID(buffer_iid, __uuidof(ID3D12Resource2)))
                {
                    InitialResourceExtraInfo(
                        replay_object_info->capture_id, surface, D3D12_RESOURCE_STATE_PRESENT, false);

                    auto res_info           = GetExtraInfo<D3D12ResourceInfo>(object_info);
                    res_info->swap_chain_id = replay_object_info->capture_id;
                    res_info->buffer_index  = buffer;
                    if (virtual_swapchain != nullptr)
                    {
                        const auto replay_buffer_index = virtual_swapchain->MapCaptureToReplay(buffer);
                        res_info->replay_buffer_index =
                            replay_buffer_index.value_or(std::numeric_limits<uint32_t>::max());
                    }
                    else
                    {
                        res_info->replay_buffer_index = buffer;
                    }
                    res_info->parent_id = format::kNullHandleId;
                }

                // Increment the replay reference to prevent the swapchain image info entry from being removed from the
                // object info table while the swapchain is active.
                ++object_info->extra_ref;

                // Store the surface's HandleId so the reference can be released later.
                swapchain_info->image_ids[buffer] = *surface->GetPointer();
            }

            if (virtual_swapchain != nullptr)
            {
                virtual_swapchain->MarkBuffersExposed();
            }
        }
    }
    else if ((virtual_swapchain != nullptr) && FAILED(replay_result))
    {
        GFXRECON_LOG_ERROR("DX12 virtual swapchain GetBuffer failed at block %" PRIu64 " for swapchain %" PRIu64
                           " (HRESULT: 0x%08X)",
                           GetCurrentBlockIndex(),
                           replay_object_info->capture_id,
                           replay_result);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideResizeBuffers(DxObjectInfo* replay_object_info,
                                                      HRESULT       original_result,
                                                      UINT          buffer_count,
                                                      UINT          width,
                                                      UINT          height,
                                                      DXGI_FORMAT   new_format,
                                                      UINT          flags)
{
    // A resize that failed at capture must not replace buffers still referenced by recorded GPU work.
    if (FAILED(original_result))
    {
        GFXRECON_LOG_WARNING("Ignoring IDXGISwapChain::ResizeBuffers operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    ReplaceWindowedResolution(width, height);

    auto replay_object     = static_cast<IDXGISwapChain*>(replay_object_info->object);
    auto swapchain_info    = GetExtraInfo<DxgiSwapchainInfo>(replay_object_info);
    auto virtual_swapchain = (swapchain_info != nullptr) ? swapchain_info->virtual_swapchain.get()
                                                         : static_cast<Dx12VirtualSwapchain*>(nullptr);

    auto replay_result = replay_object->ResizeBuffers(buffer_count, width, height, new_format, flags);

    if (SUCCEEDED(replay_result))
    {
        const UINT resized_buffer_count =
            ((buffer_count == 0) && (swapchain_info != nullptr)) ? swapchain_info->buffer_count : buffer_count;
        ResetSwapchainImages(replay_object_info, resized_buffer_count, width, height);
        if (swapchain_info != nullptr)
        {
            swapchain_info->buffer_count = resized_buffer_count;
        }

        if (virtual_swapchain != nullptr)
        {
            const HRESULT init_result = virtual_swapchain->Reset(resized_buffer_count);
            if (FAILED(init_result))
            {
                GFXRECON_LOG_ERROR("DX12 virtual swapchain ResizeBuffers reinitialization failed at block %" PRIu64
                                   " for swapchain %" PRIu64 " (HRESULT: 0x%08X)",
                                   GetCurrentBlockIndex(),
                                   replay_object_info->capture_id,
                                   init_result);
                return init_result;
            }
        }
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideResizeBuffers1(DxObjectInfo*                    replay_object_info,
                                                       HRESULT                          original_result,
                                                       UINT                             buffer_count,
                                                       UINT                             width,
                                                       UINT                             height,
                                                       DXGI_FORMAT                      new_format,
                                                       UINT                             flags,
                                                       PointerDecoder<UINT>*            node_mask,
                                                       HandlePointerDecoder<IUnknown*>* present_queue)
{
    if (FAILED(original_result))
    {
        GFXRECON_LOG_WARNING("Ignoring IDXGISwapChain3::ResizeBuffers1 operation that failed at capture with result %s",
                             enumutil::GetResultValueString(original_result).c_str());
        return original_result;
    }

    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));

    ReplaceWindowedResolution(width, height);

    auto replay_object     = static_cast<IDXGISwapChain3*>(replay_object_info->object);
    auto swapchain_info    = GetExtraInfo<DxgiSwapchainInfo>(replay_object_info);
    auto virtual_swapchain = (swapchain_info != nullptr) ? swapchain_info->virtual_swapchain.get()
                                                         : static_cast<Dx12VirtualSwapchain*>(nullptr);

    auto replay_result = replay_object->ResizeBuffers1(
        buffer_count, width, height, new_format, flags, node_mask->GetPointer(), present_queue->GetHandlePointer());

    if (SUCCEEDED(replay_result))
    {
        const UINT resized_buffer_count =
            ((buffer_count == 0) && (swapchain_info != nullptr)) ? swapchain_info->buffer_count : buffer_count;
        ResetSwapchainImages(replay_object_info, resized_buffer_count, width, height);
        if (swapchain_info != nullptr)
        {
            swapchain_info->buffer_count = resized_buffer_count;
        }

        if (virtual_swapchain != nullptr)
        {
            const HRESULT init_result = virtual_swapchain->Reset(resized_buffer_count);
            if (FAILED(init_result))
            {
                GFXRECON_LOG_ERROR("DX12 virtual swapchain ResizeBuffers1 reinitialization failed at block %" PRIu64
                                   " for swapchain %" PRIu64 " (HRESULT: 0x%08X)",
                                   GetCurrentBlockIndex(),
                                   replay_object_info->capture_id,
                                   init_result);
                return init_result;
            }
        }
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideLoadGraphicsPipeline(
    DxObjectInfo*                                                     replay_object_info,
    HRESULT                                                           original_result,
    WStringDecoder*                                                   name,
    StructPointerDecoder<Decoded_D3D12_GRAPHICS_PIPELINE_STATE_DESC>* desc,
    Decoded_GUID                                                      riid,
    HandlePointerDecoder<void*>*                                      state)
{
    // The capture layer can skip this call and return an error code to make the application think that the library is
    // invalid and must be recreated.  Replay will also skip the call if it was intentionally failed by the capture
    // layer.
    if (original_result == E_INVALIDARG)
    {
        return original_result;
    }
    else
    {
        assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (name != nullptr) &&
               (desc != nullptr) && (desc->GetPointer() != nullptr) && (state != nullptr));

        auto desc2 = desc->GetPointer();
        if (!options_.use_cached_psos)
        {
            desc2->CachedPSO.pCachedBlob           = nullptr;
            desc2->CachedPSO.CachedBlobSizeInBytes = 0;
        }

        auto replay_object = static_cast<ID3D12PipelineLibrary*>(replay_object_info->object);
        return replay_object->LoadGraphicsPipeline(
            name->GetPointer(), desc2, *riid.decoded_value, state->GetHandlePointer());
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideLoadComputePipeline(
    DxObjectInfo*                                                    replay_object_info,
    HRESULT                                                          original_result,
    WStringDecoder*                                                  name,
    StructPointerDecoder<Decoded_D3D12_COMPUTE_PIPELINE_STATE_DESC>* desc,
    Decoded_GUID                                                     riid,
    HandlePointerDecoder<void*>*                                     state)
{
    // The capture layer can skip this call and return an error code to make the application think that the library is
    // invalid and must be recreated.  Replay will also skip the call if it was intentionally failed by the capture
    // layer.
    if (original_result == E_INVALIDARG)
    {
        return original_result;
    }
    else
    {
        assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (name != nullptr) &&
               (desc != nullptr) && (desc->GetPointer() != nullptr) && (state != nullptr));

        auto desc2 = desc->GetPointer();
        if (!options_.use_cached_psos)
        {
            desc2->CachedPSO.pCachedBlob           = nullptr;
            desc2->CachedPSO.CachedBlobSizeInBytes = 0;
        }

        auto replay_object = static_cast<ID3D12PipelineLibrary*>(replay_object_info->object);
        return replay_object->LoadComputePipeline(
            name->GetPointer(), desc2, *riid.decoded_value, state->GetHandlePointer());
    }
}

HRESULT
Dx12ReplayConsumerBase::OverrideLoadPipeline(DxObjectInfo*   replay_object_info,
                                             HRESULT         original_result,
                                             WStringDecoder* name,
                                             StructPointerDecoder<Decoded_D3D12_PIPELINE_STATE_STREAM_DESC>* desc,
                                             Decoded_GUID                                                    riid,
                                             HandlePointerDecoder<void*>*                                    state)
{
    // The capture layer can skip this call and return an error code to make the application think that the library is
    // invalid and must be recreated.  Replay will also skip the call if it was intentionally failed by the capture
    // layer.
    if (original_result == E_INVALIDARG)
    {
        return original_result;
    }
    else
    {
        assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr) && (name != nullptr) &&
               (desc != nullptr) && (desc->GetPointer() != nullptr) && (state != nullptr));

        auto replay_object = static_cast<ID3D12PipelineLibrary1*>(replay_object_info->object);
        return replay_object->LoadPipeline(
            name->GetPointer(), desc->GetPointer(), *riid.decoded_value, state->GetHandlePointer());
    }
}

void* Dx12ReplayConsumerBase::OverrideGetShaderIdentifier(DxObjectInfo*            replay_object_info,
                                                          PointerDecoder<uint8_t>* original_result,
                                                          WStringDecoder*          pExportName)
{
    assert((replay_object_info != nullptr) && (replay_object_info->object != nullptr));
    auto replay_object = static_cast<ID3D12StateObjectProperties*>(replay_object_info->object);
    auto new_shader_identifier_ptr =
        static_cast<uint8_t*>(replay_object->GetShaderIdentifier(pExportName->GetPointer()));

    if ((original_result != nullptr) && !original_result->IsNull() && (new_shader_identifier_ptr != nullptr))
    {
        shader_id_map_.Add(original_result->GetPointer(), new_shader_identifier_ptr);
        shader_id_map_.Add(replay_object_info->capture_id, original_result->GetPointer(), new_shader_identifier_ptr);
    }

    return new_shader_identifier_ptr;
}

void Dx12ReplayConsumerBase::OverrideSetPipelineStackSize(DxObjectInfo* replay_object,
                                                          UINT64        pipeline_stack_size_in_bytes)
{
    assert((replay_object != nullptr) && (replay_object->object != nullptr));
    auto state_object = static_cast<ID3D12StateObjectProperties*>(replay_object->object);

    UINT64 ps_size = state_object->GetPipelineStackSize();
    if (ps_size != pipeline_stack_size_in_bytes)
    {
        GFXRECON_LOG_DEBUG("Setting pipeline stack size to %" PRIu64 " bytes (was %" PRIu64 ") for state object %d",
                           ps_size,
                           pipeline_stack_size_in_bytes,
                           replay_object->capture_id);
    }

    state_object->SetPipelineStackSize(ps_size);
}

void Dx12ReplayConsumerBase::ResetSwapchainImages(DxObjectInfo* info,
                                                  uint32_t      buffer_count,
                                                  uint32_t      width,
                                                  uint32_t      height)
{
    auto swapchain_info = GetExtraInfo<DxgiSwapchainInfo>(info);
    if (swapchain_info != nullptr)
    {
        // If ResizeBuffers is called with buffer_count == 0, the number of swapchain buffers doesn't change
        if (buffer_count == 0)
        {
            buffer_count = static_cast<uint32_t>(swapchain_info->image_ids.size());
        }

        // Clear the old info entries from the object info table and reset the swapchain info's image count.
        ReleaseSwapchainImages(swapchain_info);

        swapchain_info->image_ids.resize(buffer_count);
        std::fill(swapchain_info->image_ids.begin(), swapchain_info->image_ids.end(), format::kNullHandleId);

        if (swapchain_info->window != nullptr)
        {
            // Resize the swapchain's window.
            swapchain_info->window->SetSize(width, height);
            arm_features_->CheckSwapchainSize(
                static_cast<IDXGISwapChain*>(info->object), info->capture_id, width, height);
        }
    }
}

void Dx12ReplayConsumerBase::ReleaseSwapchainImages(DxgiSwapchainInfo* info)
{
    if (info != nullptr)
    {
        for (auto image_id : info->image_ids)
        {
            auto image_info = GetObjectInfo(image_id);
            if ((image_info != nullptr) && (image_info->extra_ref > 0))
            {
                --(image_info->extra_ref);
                if ((image_info->ref_count == 0) && (image_info->extra_ref == 0))
                {
                    RemoveObject(image_info);
                }
            }
        }

        info->image_ids.clear();
    }
}

bool Dx12ReplayConsumerBase::WaitIdle(DWORD milliseconds)
{
    bool success = true;

    const UINT kWaitLoopCount = 100;
    auto       wait_for_fence = [&](ID3D12Fence* fence, HANDLE sync_event, UINT64 value) {
        if (FAILED(fence->SetEventOnCompletion(value, sync_event)))
        {
            return false;
        }

        if (milliseconds == INFINITE)
        {
            return WaitForSingleObject(sync_event, milliseconds) == WAIT_OBJECT_0;
        }

        UINT loop_count = 0;
        do
        {
            auto result = WaitForSingleObject(sync_event, milliseconds);
            if (result == WAIT_OBJECT_0)
            {
                return true;
            }
            if (result != WAIT_TIMEOUT)
            {
                return false;
            }
            loop_count++;
        } while ((fence->GetCompletedValue() < value) && (loop_count < kWaitLoopCount));

        return true;
    };

    for (auto& entry : object_info_table_)
    {
        auto& info = entry.second;
        if (info.extra_info != nullptr)
        {
            auto extra_info = info.extra_info.get();
            if (extra_info->extra_info_type == DxObjectInfoType::kID3D12CommandQueueInfo)
            {
                auto queue_info = static_cast<D3D12CommandQueueInfo*>(extra_info);
                auto queue      = static_cast<ID3D12CommandQueue*>(info.object);
                auto sync_event = GetEventObject(kInternalEventId, true);

                if (sync_event != nullptr)
                {
                    if (!queue_info->pending_events.empty())
                    {
                        // Force-signal unresolved fence waits during shutdown so queues can drain
                        // when the corresponding signals are missing from the capture.
                        // This does not recreate the missing producer work; dependent GPU work may
                        // use stale data. Queue completion is still awaited using a separate fence.
                        for (const auto& event : queue_info->pending_events)
                        {
                            if (event.is_wait && !event.is_signaled)
                            {
                                auto fence = static_cast<ID3D12Fence*>(event.fence_info->object);
                                if (fence != nullptr)
                                {
                                    if (fence->GetCompletedValue() < event.value)
                                    {
                                        fence->Signal(event.value);
                                    }
                                }
                            }
                        }
                    }

                    if (queue_info->sync_fence == nullptr)
                    {
                        // Create a temporary fence to wait on the object.
                        // Get the parent device, create a fence, and wait on queue operations to complete.
                        graphics::dx12::ID3D12DeviceComPtr device;
                        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
                        {
                            graphics::dx12::ID3D12FenceComPtr fence;
                            if (SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
                            {
                                if (SUCCEEDED(queue->Signal(fence, 1)))
                                {
                                    success &= wait_for_fence(fence, sync_event, 1);
                                }
                                else
                                {
                                    success = false;
                                }
                            }
                        }
                    }
                    else
                    {
                        // The --sync option was specified, so the queue already has a fence for synchronization.
                        auto& sync_fence = queue_info->sync_fence;
                        if (SUCCEEDED(queue->Signal(sync_fence, ++queue_info->sync_value)))
                        {
                            success &= wait_for_fence(sync_fence, sync_event, queue_info->sync_value);
                        }
                        else
                        {
                            success = false;
                        }
                    }
                }
            }
        }
    }
    return success;
}

void Dx12ReplayConsumerBase::DestroyObjectExtraInfo(DxObjectInfo* info, bool release_extra_refs)
{
    if (info->extra_info != nullptr)
    {
        auto extra_info = info->extra_info.get();
        if (extra_info->extra_info_type == DxObjectInfoType::kID3D12ResourceInfo)
        {
            auto resource_info = static_cast<D3D12ResourceInfo*>(extra_info);

            if (resource_info->capture_address_ != 0)
            {
                GFXRECON_ASSERT(resource_info->replay_address_ != 0);

                gpu_va_map_.Remove(info->capture_id, resource_info->capture_address_);

                if (resource_value_mapper_ != nullptr)
                {
                    resource_value_mapper_->RemoveResourceGpuVa(
                        info->capture_id, resource_info->replay_address_, resource_info->capture_address_);
                }
            }

            for (const auto& entry : resource_info->mapped_memory_info)
            {
                auto& mapped_info      = entry.second;
                auto  mapped_memory_it = mapped_memory_.find(mapped_info.memory_id);
                if (mapped_memory_it != mapped_memory_.end())
                {
                    mapped_memory_it->second.ref_count -= mapped_info.count;
                    if (mapped_memory_it->second.ref_count == 0)
                    {
                        mapped_memory_.erase(mapped_info.memory_id);
                    }
                }
            }
        }
        else if (extra_info->extra_info_type == DxObjectInfoType::kID3D12CommandQueueInfo)
        {
            auto command_queue_info = static_cast<D3D12CommandQueueInfo*>(extra_info);
            if (command_queue_info->sync_event != nullptr)
            {
                CloseHandle(command_queue_info->sync_event);
            }
        }
        else if (extra_info->extra_info_type == DxObjectInfoType::kID3D12DescriptorHeapInfo)
        {
            auto heap_info = static_cast<D3D12DescriptorHeapInfo*>(extra_info);
            descriptor_map_.RemoveGpuDescriptorHeap(heap_info->capture_gpu_addr_begin);

            if (resource_value_mapper_ != nullptr)
            {
                resource_value_mapper_->RemoveGpuDescriptorHeap(heap_info->capture_gpu_addr_begin);
            }
        }
        else if (extra_info->extra_info_type == DxObjectInfoType::kID3D12HeapInfo)
        {
            auto heap_info = static_cast<D3D12HeapInfo*>(extra_info);

            if (heap_info->external_allocation != nullptr)
            {
                VirtualFree(heap_info->external_allocation, 0, MEM_RELEASE);
            }
            if (heap_info->external_handle != nullptr)
            {
                CloseHandle(heap_info->external_handle);
            }
        }
        else if (extra_info->extra_info_type == DxObjectInfoType::kIDxgiSwapchainInfo)
        {
            auto swapchain_info = static_cast<DxgiSwapchainInfo*>(extra_info);
            if (swapchain_info->is_fullscreen == true)
            {
                static_cast<IDXGISwapChain*>(info->object)->SetFullscreenState(false, nullptr);
            }

            if (release_extra_refs)
            {
                ReleaseSwapchainImages(swapchain_info);
            }
            auto wsi_context    = application_ ? application_->GetWsiContext("", true) : nullptr;
            auto window_factory = wsi_context ? wsi_context->GetWindowFactory() : nullptr;
            if (window_factory)
            {
                window_factory->Destroy(swapchain_info->window);
            }
            active_windows_.erase(swapchain_info->window);

            if (swapchain_info->hwnd_id != 0)
            {
                window_handles_.erase(swapchain_info->hwnd_id);
            }
        }

        info->extra_info.reset();
    }
}

void Dx12ReplayConsumerBase::DestroyActiveObject(DxObjectInfo* info)
{
    DestroyObjectExtraInfo(info, false);

    // Some DX objects can be destroyed transitively by their parent objects
    // before this final cleanup pass, leaving stale pointers in the table.
    // Avoid calling Release() here to prevent dereferencing freed COM objects
    // during process shutdown.
    info->object = nullptr;
}

/**
 * @brief Destroys all active DirectX 12 objects in a defined order.
 *
 * This function iterates through the `object_info_table_`, categorizing
 * DirectX 12 objects based on their types and storing them in buckets.
 * It then destroys the objects in a specific order defined by the
 * `kOrder` array to ensure proper resource management and avoid
 * dependency issues. Finally, any remaining uncategorized objects
 * are destroyed.
 *
 * The destruction order is as follows:
 * - ID3D12ResourceInfo
 * - ID3D12DescriptorHeapInfo
 * - ID3D12FenceInfo
 * - ID3D12CommandSignatureInfo
 * - ID3D12PipelineLibraryInfo
 * - ID3D12RootSignatureInfo
 * - ID3D12StateObjectInfo
 * - ID3D12StateObjectPropertiesInfo
 * - ID3D12HeapInfo
 * - ID3D12CommandListInfo
 * - IDxgiSwapchainInfo
 * - ID3D12CommandQueueInfo
 * - ID3D12DeviceInfo
 *
 * After processing all categorized objects, the function clears the
 * `object_info_table_` to free up resources.
 *
 * @note This function is responsible for cleaning up resources to prevent memory leaks.
 */
void Dx12ReplayConsumerBase::DestroyActiveObjects()
{
    // Define the order in which different types of DirectX 12 objects should be destroyed.
    static constexpr DxObjectInfoType kOrder[] = {
        DxObjectInfoType::kID3D12ResourceInfo,
        DxObjectInfoType::kID3D12DescriptorHeapInfo,
        DxObjectInfoType::kID3D12FenceInfo,
        DxObjectInfoType::kID3D12CommandSignatureInfo,
        DxObjectInfoType::kID3D12PipelineLibraryInfo,
        DxObjectInfoType::kID3D12RootSignatureInfo,
        DxObjectInfoType::kID3D12StateObjectInfo,
        DxObjectInfoType::kID3D12StateObjectPropertiesInfo,
        DxObjectInfoType::kID3D12HeapInfo,
        DxObjectInfoType::kID3D12CommandListInfo,
        DxObjectInfoType::kIDxgiSwapchainInfo,
        DxObjectInfoType::kID3D12CommandQueueInfo,
        DxObjectInfoType::kID3D12DeviceInfo,
    };

    // Bucket the objects by their type for ordered destruction.
    std::unordered_map<DxObjectInfoType, std::vector<DxObjectInfo*>> buckets;
    buckets.reserve(std::size(kOrder) + 1);
    std::vector<DxObjectInfo*> others;
    others.reserve(object_info_table_.size());

    for (auto& kv : object_info_table_)
    {
        DxObjectInfo* info = &kv.second;
        if (info->extra_info)
        {
            buckets[info->extra_info->extra_info_type].push_back(info);
        }
        else
        {
            others.push_back(info);
        }
    }

    // Destroy objects in the defined order.
    for (DxObjectInfoType type : kOrder)
    {
        auto it = buckets.find(type);
        if (it != buckets.end())
        {
            for (DxObjectInfo* info : it->second)
            {
                DestroyActiveObject(info);
            }
        }
    }

    // Destroy any remaining objects that were not categorized.
    for (DxObjectInfo* info : others)
    {
        DestroyActiveObject(info);
    }

    object_info_table_.clear();
}

void Dx12ReplayConsumerBase::DestroyActiveWindows()
{
    auto wsi_context    = application_ ? application_->GetWsiContext("", true) : nullptr;
    auto window_factory = wsi_context ? wsi_context->GetWindowFactory() : nullptr;
    if (window_factory)
    {
        for (auto window : active_windows_)
        {
            window_factory->Destroy(window);
        }
    }
    active_windows_.clear();
    window_handles_.clear();
}

void Dx12ReplayConsumerBase::DestroyActiveEvents()
{
    for (const auto& entry : event_objects_)
    {
        CloseHandle(entry.second);
    }

    event_objects_.clear();
}

void Dx12ReplayConsumerBase::DestroyHeapAllocations()
{
    for (const auto& entry : heap_allocations_)
    {
        VirtualFree(entry.second, 0, MEM_RELEASE);
    }

    heap_allocations_.clear();
}

void Dx12ReplayConsumerBase::ProcessQueueSignal(DxObjectInfo* queue_info, DxObjectInfo* fence_info, uint64_t value)
{
    auto queue_extra_info = GetExtraInfo<D3D12CommandQueueInfo>(queue_info);
    if (queue_extra_info != nullptr)
    {
        // If the queue is empty, there are no pending wait operations and the fence signal operation can be
        // processed immediately.
        if (queue_extra_info->pending_events.empty())
        {
            ProcessFenceSignal(fence_info, value);
        }
        else
        {
            // Add an entry for the signal operation to the queue, to be processed after any pending wait operations
            // complete.
            queue_extra_info->pending_events.push_back(CreateSignalQueueSyncEvent(fence_info, value));
        }
    }
}

void Dx12ReplayConsumerBase::ProcessQueueWait(DxObjectInfo* queue_info, DxObjectInfo* fence_info, uint64_t value)
{
    auto queue_extra_info = GetExtraInfo<D3D12CommandQueueInfo>(queue_info);
    auto fence_extra_info = GetExtraInfo<D3D12FenceInfo>(fence_info);
    if ((queue_extra_info != nullptr) && (fence_extra_info != nullptr))
    {
        // If the value has not already been signaled, a pending wait operation needs to be added to the queue.
        if (value > fence_extra_info->last_signaled_value)
        {
            // Add the an entry to the operation queue for the wait.  Signal operations that are added to the queue
            // after the wait entry will not be processed until after the wait is processed.
            queue_extra_info->pending_events.push_back(CreateWaitQueueSyncEvent(fence_info, value));

            // Add the pointer to the queue info structure to the fence's pending signal list so that the queue can
            // be notified when the fence receives a signal operation for the current value.
            auto& waiting_objects = fence_extra_info->waiting_objects[value];
            waiting_objects.wait_queues.push_back(queue_info);
        }
    }
}

void Dx12ReplayConsumerBase::ProcessFenceSignal(DxObjectInfo* info, uint64_t value)
{
    auto fence_info = GetExtraInfo<D3D12FenceInfo>(info);
    if (fence_info != nullptr)
    {
        // Process objects waiting for the fence's value up through the new value.
        fence_info->last_signaled_value = value;
        auto range_begin                = fence_info->waiting_objects.begin();
        auto range_end                  = fence_info->waiting_objects.upper_bound(value);
        if (range_begin != range_end)
        {
            while (range_begin != range_end)
            {
                auto waiting_objects = std::move(range_begin->second);
                fence_info->waiting_objects.erase(range_begin);
                for (auto event_object : waiting_objects.wait_events)
                {
                    WaitForFenceEvent(info->capture_id, event_object);
                }

                for (auto queue_info : waiting_objects.wait_queues)
                {
                    SignalWaitingQueue(queue_info, info, value);
                }
                range_begin = fence_info->waiting_objects.begin();
                range_end   = fence_info->waiting_objects.upper_bound(value);
            }
        }
    }
}

void Dx12ReplayConsumerBase::SignalWaitingQueue(DxObjectInfo* queue_info, DxObjectInfo* fence_info, uint64_t value)
{
    auto fence_extra_info = static_cast<D3D12FenceInfo*>(fence_info->extra_info.get());
    auto queue_extra_info = static_cast<D3D12CommandQueueInfo*>(queue_info->extra_info.get());
    if ((queue_extra_info != nullptr) && (fence_extra_info != nullptr))
    {
        // Process any pending entries in the wait queue until reaching a wait event with a value that is greater
        // than the specified value.
        auto& event_queue = queue_extra_info->pending_events;

        // Do a first pass of the queue entries, setting the outstanding wait entries for the current fence and
        // value to signaled.
        for (auto& entry : event_queue)
        {
            if (entry.is_wait && (entry.fence_info == fence_info) && (entry.value <= value))
            {
                entry.is_signaled = true;
            }
        }

        // Process entries in the queue until we encounter a wait operation that is not yet signaled.
        while (!event_queue.empty())
        {
            auto& front = event_queue.front();

            if (front.is_wait)
            {
                if (!front.is_signaled)
                {
                    break;
                }

                event_queue.pop_front();
            }
            else
            {
                auto event_function = std::move(front.event_function);
                event_queue.pop_front();
                event_function();
            }
        }
    }
}

HANDLE Dx12ReplayConsumerBase::GetEventObject(uint64_t event_id, bool reset)
{
    HANDLE event_object = nullptr;

    auto event_entry = event_objects_.find(event_id);
    if (event_entry != event_objects_.end())
    {
        event_object = event_entry->second;
        if (reset)
        {
            ResetEvent(event_object);
        }
    }
    else
    {
        event_object = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (event_object != nullptr)
        {
            event_objects_[event_id] = event_object;
        }
        else
        {
            GFXRECON_LOG_ERROR("Event creation failed for ID3D12Fence::SetEventOnCompletion");
        }
    }

    return event_object;
}

void Dx12ReplayConsumerBase::WaitForFenceEvent(format::HandleId fence_id, HANDLE event_object)
{
    auto wait_result = WaitForSingleObject(event_object, kDefaultWaitTimeout);

    if (wait_result == WAIT_TIMEOUT)
    {
        GFXRECON_LOG_WARNING("Wait operation timed out for ID3D12Fence object %" PRId64 " synchronization", fence_id);
    }
    else if (FAILED(wait_result))
    {
        GFXRECON_LOG_WARNING("Wait operation failed with error 0x%x for ID3D12Fence object %" PRId64 " synchronization",
                             wait_result,
                             fence_id);
    }
}

void Dx12ReplayConsumerBase::SetDebugMsgFilter(std::vector<DXGI_INFO_QUEUE_MESSAGE_ID> denied_msgs,
                                               std::vector<DXGI_INFO_QUEUE_MESSAGE_ID> allowed_msgs)
{
    HRESULT                ok;
    UINT                   denied_filter_size  = static_cast<UINT>(denied_msgs.size());
    UINT                   allowed_filter_size = static_cast<UINT>(allowed_msgs.size());
    DXGI_INFO_QUEUE_FILTER filter              = {};
    if (denied_filter_size > 0)
    {
        filter.DenyList.NumIDs  = denied_filter_size;
        filter.DenyList.pIDList = &denied_msgs[0];
    }

    if (allowed_filter_size > 0)
    {
        filter.AllowList.NumIDs  = allowed_filter_size;
        filter.AllowList.pIDList = &allowed_msgs[0];
    }
    ok = info_queue_->AddRetrievalFilterEntries(DXGI_DEBUG_ALL, &filter);
    if (ok != S_OK)
    {
        GFXRECON_LOG_WARNING("Adding denied storage filter was not successful");
    }
}

void Dx12ReplayConsumerBase::ReadDebugMessages()
{
    if (info_queue_ == nullptr)
    {
        return;
    }

    auto   message_number = info_queue_->GetNumStoredMessagesAllowedByRetrievalFilters(DXGI_DEBUG_ALL);
    SIZE_T message_length = 0;

    for (auto i = 0; i < message_number; ++i)
    {
        info_queue_->GetMessage(DXGI_DEBUG_ALL, i, NULL, &message_length);
        if (message_length > current_message_length_)
        {
            debug_message_.reset();
            debug_message_          = std::make_unique<uint8_t[]>(message_length);
            current_message_length_ = message_length;
        }
        auto message = reinterpret_cast<DXGI_INFO_QUEUE_MESSAGE*>(debug_message_.get());
        auto hr      = info_queue_->GetMessage(DXGI_DEBUG_ALL, i, message, &message_length);

        switch (message->Severity)
        {
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_CORRUPTION:
                GFXRECON_LOG_ERROR("D3D12 CORRUPTION: [ID %d][BLOCK ID %" PRIu64 "] %s\n",
                                   message->ID,
                                   this->block_index_,
                                   message->pDescription);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_ERROR:
                GFXRECON_LOG_ERROR("D3D12 ERROR: [ID %d][BLOCK ID %" PRIu64 "] %s\n",
                                   message->ID,
                                   this->block_index_,
                                   message->pDescription);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_WARNING:
                GFXRECON_LOG_WARNING("D3D12 WARNING: [ID %d][BLOCK ID %" PRIu64 "] %s\n",
                                     message->ID,
                                     this->block_index_,
                                     message->pDescription);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_INFO:
                GFXRECON_LOG_INFO("D3D12 INFO: [ID %d][BLOCK ID %" PRIu64 "] %s\n",
                                  message->ID,
                                  this->block_index_,
                                  message->pDescription);
                break;
            case DXGI_INFO_QUEUE_MESSAGE_SEVERITY_MESSAGE:
                GFXRECON_LOG_INFO("D3D12 MESSAGE: [ID %d][BLOCK ID %" PRIu64 "] %s\n",
                                  message->ID,
                                  this->block_index_,
                                  message->pDescription);
                break;
            default:
                break;
        }
    }
    info_queue_->ClearStoredMessages(DXGI_DEBUG_ALL);
}

void Dx12ReplayConsumerBase::InitializeScreenshotHandler()
{
    screenshot_file_prefix_ = options_.screenshot_file_prefix;
    if (screenshot_file_prefix_.empty())
    {
        screenshot_file_prefix_ = kDefaultScreenshotFilePrefix;
    }

    screenshot_format_ = options_.screenshot_format;

    if (!options_.screenshot_dir.empty())
    {
        screenshot_file_prefix_ = util::filepath::Join(options_.screenshot_dir, screenshot_file_prefix_);
    }
    screenshot_handler_ = std::make_unique<ScreenshotHandlerBase>(
        options_.screenshot_format, options_.screenshot_ranges, options_.screenshot_interval);
}

void Dx12ReplayConsumerBase::Process_ID3D12Device_CheckFeatureSupport(format::HandleId object_id,
                                                                      HRESULT          original_result,
                                                                      D3D12_FEATURE    feature,
                                                                      const void*      feature_meta_struct_data,
                                                                      const void*      capture_feature_data,
                                                                      void*            replay_feature_data,
                                                                      UINT             feature_data_size)
{
    GFXRECON_UNREFERENCED_PARAMETER(feature_meta_struct_data);

    auto replay_object = MapObject<ID3D12Device>(object_id);

    if ((replay_object != nullptr) && (replay_feature_data != nullptr))
    {
        auto replay_result = replay_object->CheckFeatureSupport(feature, replay_feature_data, feature_data_size);

        if (feature == D3D12_FEATURE_D3D12_OPTIONS5)
        {
            auto capture_features = reinterpret_cast<const D3D12_FEATURE_DATA_D3D12_OPTIONS5*>(capture_feature_data);
            auto replay_features  = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS5*>(replay_feature_data);

            if ((capture_features->RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED) &&
                (replay_features->RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED))
            {
                GFXRECON_LOG_ERROR("The capture device supports DirectX Raytracing, but the replay device does not "
                                   "support DirectX Raytracing. The replay may fail.");
            }
        }

        CheckReplayResult("ID3D12Device::CheckFeatureSupport", original_result, replay_result);
    }
}

void Dx12ReplayConsumerBase::Process_IDXGIFactory5_CheckFeatureSupport(format::HandleId object_id,
                                                                       HRESULT          original_result,
                                                                       DXGI_FEATURE     feature,
                                                                       const void*      capture_feature_data,
                                                                       void*            replay_feature_data,
                                                                       UINT             feature_data_size)
{
    GFXRECON_UNREFERENCED_PARAMETER(capture_feature_data);

    auto replay_object = MapObject<IDXGIFactory5>(object_id);

    if ((replay_object != nullptr) && (replay_feature_data != nullptr))
    {
        auto replay_result = replay_object->CheckFeatureSupport(feature, replay_feature_data, feature_data_size);
        CheckReplayResult("IDXGIFactory5::CheckFeatureSupport", original_result, replay_result);
    }
}

void Dx12ReplayConsumerBase::Process_ID3D12Resource_WriteToSubresource(format::HandleId object_id,
                                                                       HRESULT          return_value,
                                                                       UINT             dst_subresource,
                                                                       StructPointerDecoder<Decoded_D3D12_BOX>* dst_box,
                                                                       void* src_data,
                                                                       UINT  src_row_pitch,
                                                                       UINT  src_depth_pitch)
{
    auto replay_object = GetObjectInfo(object_id);
    if ((replay_object != nullptr) && (replay_object->object != nullptr))
    {
        auto replay_result = OverrideWriteToSubresource(
            replay_object, return_value, dst_subresource, dst_box, src_data, src_row_pitch, src_depth_pitch);
        CheckReplayResult("ID3D12Resource_WriteToSubresource", return_value, replay_result);
    }
}

IDXGIAdapter* Dx12ReplayConsumerBase::GetAdapter()
{
    IDXGIAdapter* adapter_found = render_adapter_;

    if (options_.override_gpu_index >= 0)
    {
        for (const auto& adapter : adapters_)
        {
            if (adapter.second.adapter.GetInterfacePtr() == adapter_found)
            {
                if (graphics::dx12::IsSoftwareAdapter(adapter.second.internal_desc) == true)
                {
                    GFXRECON_LOG_WARNING("The selected adapter is a software adapter. The replay may fail.")
                }
                break;
            }
        }
    }
    else
    {
        // User did not request a specific adapter, so try to find a HW one
        for (const auto& adapter : adapters_)
        {
            if (graphics::dx12::IsSoftwareAdapter(adapter.second.internal_desc) == false)
            {
                adapter_found = adapter.second.adapter.GetInterfacePtr();
                break;
            }
        }
        if (adapter_found == nullptr)
        {
            GFXRECON_LOG_WARNING("Could not find suitable HW adapter. The replay may fail.")
        }
    }

    return adapter_found;
}

// Helper to initialize the resource's D3D12ResourceInfo and set its is_reserved_resource = true.
static void SetIsReservedResource(HandlePointerDecoder<void*>* resource)
{
    auto resource_object_info = static_cast<DxObjectInfo*>(resource->GetConsumerData(0));

    GFXRECON_ASSERT(resource_object_info != nullptr);

    // This function is called from reserved resource creation, so extra_info should not exist yet.
    GFXRECON_ASSERT(resource_object_info->extra_info == nullptr);

    auto resource_info                  = std::make_unique<D3D12ResourceInfo>();
    resource_info->is_reserved_resource = true;
    resource_object_info->extra_info    = std::move(resource_info);
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateReservedResource(
    DxObjectInfo*                                      device_object_info,
    HRESULT                                            original_result,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>* desc,
    D3D12_RESOURCE_STATES                              initial_state,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*   optimized_clear_value,
    Decoded_GUID                                       riid,
    HandlePointerDecoder<void*>*                       resource)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(device_object_info, desc, nullptr, initial_state, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateReservedResource(
        desc->GetPointer(), initial_state, optimized_clear_value->GetPointer(), *riid.decoded_value, resource);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(device_object_info->capture_id, resource, initial_state, true);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateReservedResource1(
    DxObjectInfo*                                      device_object_info,
    HRESULT                                            original_result,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>* desc,
    D3D12_RESOURCE_STATES                              initial_state,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*   optimized_clear_value,
    DxObjectInfo*                                      protected_session_object_info,
    Decoded_GUID                                       riid,
    HandlePointerDecoder<void*>*                       resource)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    auto                            device4           = static_cast<ID3D12Device4*>(device_object_info->object);
    ID3D12ProtectedResourceSession* protected_session = nullptr;
    if (protected_session_object_info != nullptr)
    {
        protected_session = static_cast<ID3D12ProtectedResourceSession*>(protected_session_object_info->object);
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(device_object_info, desc, nullptr, initial_state, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateReservedResource1(desc->GetPointer(),
                                                            initial_state,
                                                            optimized_clear_value->GetPointer(),
                                                            protected_session,
                                                            *riid.decoded_value,
                                                            resource);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(device_object_info->capture_id, resource, initial_state, true);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateReservedResource2(
    DxObjectInfo*                                      device_object_info,
    HRESULT                                            original_result,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>* desc,
    D3D12_BARRIER_LAYOUT                               initial_layout,
    StructPointerDecoder<Decoded_D3D12_CLEAR_VALUE>*   optimized_clear_value,
    DxObjectInfo*                                      protected_session_object_info,
    UINT32                                             num_castable_formats,
    PointerDecoder<DXGI_FORMAT>*                       castable_formats,
    Decoded_GUID                                       riid,
    HandlePointerDecoder<void*>*                       resource)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    auto                            device10          = static_cast<ID3D12Device10*>(device_object_info->object);
    ID3D12ProtectedResourceSession* protected_session = nullptr;
    if (protected_session_object_info != nullptr)
    {
        protected_session = static_cast<ID3D12ProtectedResourceSession*>(protected_session_object_info->object);
    }

    // Playback will use this resource
    auto resource_id = *resource->GetPointer();
    arm_features_->SetResourceReplayRequiredSize(
        device_object_info, desc, nullptr, D3D12_RESOURCE_STATE_COMMON, resource_id);

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    auto replay_result = allocator->CreateReservedResource2(desc->GetPointer(),
                                                            initial_layout,
                                                            optimized_clear_value->GetPointer(),
                                                            protected_session,
                                                            num_castable_formats,
                                                            castable_formats->GetPointer(),
                                                            *riid.decoded_value,
                                                            resource);

    if (SUCCEEDED(replay_result))
    {
        InitialResourceExtraInfo(device_object_info->capture_id, resource, D3D12_RESOURCE_STATE_COMMON, true);
    }

    return replay_result;
}

inline bool CompareCaptureReplayPointerDecoder(PointerDecoder<UINT>* pointer_decoder) {}

inline bool IsEqualD3D12PackedMipInfo(StructPointerDecoder<Decoded_D3D12_PACKED_MIP_INFO>* pPackedMipDesc)
{
    auto capture_NumStandardMips                 = pPackedMipDesc->GetPointer()->NumStandardMips;
    auto capture_NumPackedMips                   = pPackedMipDesc->GetPointer()->NumPackedMips;
    auto capture_NumTilesForPackedMips           = pPackedMipDesc->GetPointer()->NumTilesForPackedMips;
    auto capture_StartTileIndexInOverallResource = pPackedMipDesc->GetPointer()->StartTileIndexInOverallResource;

    auto replay_NumStandardMips                 = pPackedMipDesc->GetOutputPointer()->NumStandardMips;
    auto replay_NumPackedMips                   = pPackedMipDesc->GetOutputPointer()->NumPackedMips;
    auto replay_NumTilesForPackedMips           = pPackedMipDesc->GetOutputPointer()->NumTilesForPackedMips;
    auto replay_StartTileIndexInOverallResource = pPackedMipDesc->GetOutputPointer()->StartTileIndexInOverallResource;

    return capture_NumStandardMips == replay_NumStandardMips && capture_NumPackedMips == replay_NumPackedMips &&
           capture_NumTilesForPackedMips == replay_NumTilesForPackedMips &&
           capture_StartTileIndexInOverallResource == replay_StartTileIndexInOverallResource;
}

inline bool IsEqualD3D12TileShape(StructPointerDecoder<Decoded_D3D12_TILE_SHAPE>* pStandardTileShapeForNonPackedMips)
{
    auto capture_WidthInTexels  = pStandardTileShapeForNonPackedMips->GetPointer()->WidthInTexels;
    auto capture_HeightInTexels = pStandardTileShapeForNonPackedMips->GetPointer()->HeightInTexels;
    auto capture_DepthInTexels  = pStandardTileShapeForNonPackedMips->GetPointer()->DepthInTexels;

    auto replay_WidthInTexels  = pStandardTileShapeForNonPackedMips->GetOutputPointer()->WidthInTexels;
    auto replay_HeightInTexels = pStandardTileShapeForNonPackedMips->GetOutputPointer()->HeightInTexels;
    auto replay_DepthInTexels  = pStandardTileShapeForNonPackedMips->GetOutputPointer()->DepthInTexels;

    return capture_WidthInTexels == replay_WidthInTexels && capture_HeightInTexels == replay_HeightInTexels &&
           capture_DepthInTexels == replay_DepthInTexels;
}

void Dx12ReplayConsumerBase::OverrideGetResourceTiling(
    DxObjectInfo*                                           device_object_info,
    DxObjectInfo*                                           in_pTiledResource,
    PointerDecoder<UINT>*                                   pNumTilesForEntireResource,
    StructPointerDecoder<Decoded_D3D12_PACKED_MIP_INFO>*    pPackedMipDesc,
    StructPointerDecoder<Decoded_D3D12_TILE_SHAPE>*         pStandardTileShapeForNonPackedMips,
    PointerDecoder<UINT>*                                   pNumSubresourceTilings,
    UINT                                                    FirstSubresourceTilingToGet,
    StructPointerDecoder<Decoded_D3D12_SUBRESOURCE_TILING>* pSubresourceTilingsForNonPackedMips)
{
    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);
    GFXRECON_ASSERT(in_pTiledResource != nullptr);

    auto device         = static_cast<ID3D12Device*>(device_object_info->object);
    auto pTiledResource = static_cast<ID3D12Resource*>(in_pTiledResource->object);

    UINT capture_NumTilesForEntireResource = 0;
    if (pNumTilesForEntireResource->GetPointer())
    {
        capture_NumTilesForEntireResource = *pNumTilesForEntireResource->GetPointer();
    }
    UINT capture_NumSubresourceTilings = 0;
    if (pNumSubresourceTilings->GetPointer())
    {
        capture_NumSubresourceTilings = *pNumSubresourceTilings->GetPointer();
    }
    auto replay_NumSubresourceTilings = capture_NumSubresourceTilings;

    auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object_info);
    auto allocator   = device_info->allocator.get();
    GFXRECON_ASSERT((device_info != nullptr) && (allocator != nullptr));
    allocator->GetResourceTiling(pTiledResource,
                                 pNumTilesForEntireResource->GetOutputPointer(),
                                 pPackedMipDesc->GetOutputPointer(),
                                 pStandardTileShapeForNonPackedMips->GetOutputPointer(),
                                 &replay_NumSubresourceTilings,
                                 FirstSubresourceTilingToGet,
                                 pSubresourceTilingsForNonPackedMips->GetOutputPointer());

    UINT replay_NumTilesForEntireResource = 0;
    if (pNumTilesForEntireResource->GetPointer())
    {
        replay_NumTilesForEntireResource = *pNumTilesForEntireResource->GetOutputPointer();
    }

    if (capture_NumTilesForEntireResource != replay_NumTilesForEntireResource ||
        capture_NumSubresourceTilings != replay_NumSubresourceTilings)
    {
        GFXRECON_LOG_WARNING("Replay resource tiling is different with captured resource tiling!");
    }

    if (pPackedMipDesc->GetPointer())
    {
        if (!IsEqualD3D12PackedMipInfo(pPackedMipDesc))
        {
            GFXRECON_LOG_WARNING("Replay resource tiling is different with captured resource tiling for packed mip!");
        }
    }

    if (pStandardTileShapeForNonPackedMips->GetPointer())
    {
        if (!IsEqualD3D12TileShape(pStandardTileShapeForNonPackedMips))
        {
            GFXRECON_LOG_WARNING(
                "Replay resource tiling is different with captured resource tiling for standard tile shape!");
        }
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateGraphicsPipelineState(
    DxObjectInfo*                                                     device_object_info,
    HRESULT                                                           original_result,
    StructPointerDecoder<Decoded_D3D12_GRAPHICS_PIPELINE_STATE_DESC>* pDesc,
    Decoded_GUID                                                      riid,
    HandlePointerDecoder<void*>*                                      pipelineState)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    HRESULT replay_result = E_FAIL;

    auto device = static_cast<ID3D12Device*>(device_object_info->object);

    auto pDesc2 = pDesc->GetPointer();
    if (!options_.use_cached_psos)
    {
        pDesc2->CachedPSO.pCachedBlob           = nullptr;
        pDesc2->CachedPSO.CachedBlobSizeInBytes = 0;
    }

    // If shader replacement and cached PSOs are both enabled,
    // the shader replacement will cause the cached PSO data to be invalid,
    // one or the other must be disabled in this case to avoid replay failures.
    if (original_result != S_OK || options_.replace_shader_dir.empty())
    {
        replay_result =
            device->CreateGraphicsPipelineState(pDesc2, *riid.decoded_value, pipelineState->GetHandlePointer());
        return replay_result;
    }
    else if (options_.use_cached_psos && !options_.replace_shader_dir.empty())
    {
        // If cached PSOs and shader replacement are both enabled, replay may fail. Log a warning in this case.
        GFXRECON_LOG_WARNING("Using cached PSOs and shader replacement enabled during replay may cause replay "
                             "failures, disabling cached PSOs.");
        pDesc2->CachedPSO.pCachedBlob           = nullptr;
        pDesc2->CachedPSO.CachedBlobSizeInBytes = 0;
    }

    auto override_desc = *pDesc2;

    struct ShaderReplacementCache
    {
        std::vector<std::unique_ptr<char[]>> codes;
        std::vector<size_t>                  sizes;
    };
    auto     cache     = std::make_shared<ShaderReplacementCache>();
    uint64_t handle_id = *pipelineState->GetPointer();

    // Vertex shader
    auto& vertex_shader = pDesc2->VS;
    if (vertex_shader.BytecodeLength > 0 && vertex_shader.pShaderBytecode != nullptr)
    {
        std::unique_ptr<char[]> code;
        size_t                  file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir, handle_id, graphics::Dx12ShaderTool::ShaderType::kVertex, code, file_size))
        {
            override_desc.VS.pShaderBytecode = code.get();
            override_desc.VS.BytecodeLength  = file_size;
            cache->codes.push_back(std::move(code));
            cache->sizes.push_back(file_size);
            std::string file_path = util::filepath::Join(options_.replace_shader_dir,
                                                         graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                                             handle_id, graphics::Dx12ShaderTool::ShaderType::kVertex));
            GFXRECON_LOG_INFO("Replacement vertex shader found: %s", file_path.c_str());
        }
    }

    // Pixel shader
    auto& pixel_shader = pDesc2->PS;
    if (pixel_shader.BytecodeLength > 0 && pixel_shader.pShaderBytecode != nullptr)
    {
        std::unique_ptr<char[]> code;
        size_t                  file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir, handle_id, graphics::Dx12ShaderTool::ShaderType::kPixel, code, file_size))
        {
            override_desc.PS.pShaderBytecode = code.get();
            override_desc.PS.BytecodeLength  = file_size;
            cache->codes.push_back(std::move(code));
            cache->sizes.push_back(file_size);
            std::string file_path = util::filepath::Join(options_.replace_shader_dir,
                                                         graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                                             handle_id, graphics::Dx12ShaderTool::ShaderType::kPixel));
            GFXRECON_LOG_INFO("Replacement pixel shader found: %s", file_path.c_str());
        }
    }

    // Domain shader
    auto& domain_shader = pDesc2->DS;
    if (domain_shader.BytecodeLength > 0 && domain_shader.pShaderBytecode != nullptr)
    {
        std::unique_ptr<char[]> code;
        size_t                  file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir, handle_id, graphics::Dx12ShaderTool::ShaderType::kDomain, code, file_size))
        {
            override_desc.DS.pShaderBytecode = code.get();
            override_desc.DS.BytecodeLength  = file_size;
            cache->codes.push_back(std::move(code));
            cache->sizes.push_back(file_size);
            std::string file_path = util::filepath::Join(options_.replace_shader_dir,
                                                         graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                                             handle_id, graphics::Dx12ShaderTool::ShaderType::kDomain));
            GFXRECON_LOG_INFO("Replacement domain shader found: %s", file_path.c_str());
        }
    }

    // Hull shader
    auto& hull_shader = pDesc2->HS;
    if (hull_shader.BytecodeLength > 0 && hull_shader.pShaderBytecode != nullptr)
    {
        std::unique_ptr<char[]> code;
        size_t                  file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir, handle_id, graphics::Dx12ShaderTool::ShaderType::kHull, code, file_size))
        {
            override_desc.HS.pShaderBytecode = code.get();
            override_desc.HS.BytecodeLength  = file_size;
            cache->codes.push_back(std::move(code));
            cache->sizes.push_back(file_size);
            std::string file_path = util::filepath::Join(options_.replace_shader_dir,
                                                         graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                                             handle_id, graphics::Dx12ShaderTool::ShaderType::kHull));
            GFXRECON_LOG_INFO("Replacement hull shader found: %s", file_path.c_str());
        }
    }

    // Geometry shader
    auto& geometry_shader = pDesc2->GS;
    if (geometry_shader.BytecodeLength > 0 && geometry_shader.pShaderBytecode != nullptr)
    {
        std::unique_ptr<char[]> code;
        size_t                  file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir,
                handle_id,
                graphics::Dx12ShaderTool::ShaderType::kGeometry,
                code,
                file_size))
        {
            override_desc.GS.pShaderBytecode = code.get();
            override_desc.GS.BytecodeLength  = file_size;
            cache->codes.push_back(std::move(code));
            cache->sizes.push_back(file_size);
            std::string file_path =
                util::filepath::Join(options_.replace_shader_dir,
                                     graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                         handle_id, graphics::Dx12ShaderTool::ShaderType::kGeometry));
            GFXRECON_LOG_INFO("Replacement geometry shader found: %s", file_path.c_str());
        }
    }

    replay_result =
        device->CreateGraphicsPipelineState(&override_desc, *riid.decoded_value, pipelineState->GetHandlePointer());

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateComputePipelineState(
    DxObjectInfo*                                                    device_object_info,
    HRESULT                                                          original_result,
    StructPointerDecoder<Decoded_D3D12_COMPUTE_PIPELINE_STATE_DESC>* pDesc,
    Decoded_GUID                                                     riid,
    HandlePointerDecoder<void*>*                                     pipelineState)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    HRESULT replay_result = E_FAIL;

    auto device = static_cast<ID3D12Device*>(device_object_info->object);

    auto pDesc2 = pDesc->GetPointer();
    if (!options_.use_cached_psos)
    {
        pDesc2->CachedPSO.pCachedBlob           = nullptr;
        pDesc2->CachedPSO.CachedBlobSizeInBytes = 0;
    }

    // If shader replacement and cached PSOs are both enabled,
    // the shader replacement will cause the cached PSO data to be invalid,
    // one or the other must be disabled in this case to avoid replay failures.
    if (original_result != S_OK || options_.replace_shader_dir.empty())
    {
        replay_result =
            device->CreateComputePipelineState(pDesc2, *riid.decoded_value, pipelineState->GetHandlePointer());
        return replay_result;
    }
    else if (options_.use_cached_psos && !options_.replace_shader_dir.empty())
    {
        // If cached PSOs and shader replacement are both enabled, replay may fail. Log a warning in this case.
        GFXRECON_LOG_WARNING("Using cached PSOs and shader replacement enabled during replay may cause replay "
                             "failures, disabling cached PSOs.");
        pDesc2->CachedPSO.pCachedBlob           = nullptr;
        pDesc2->CachedPSO.CachedBlobSizeInBytes = 0;
    }

    auto override_desc = *pDesc2;

    std::unique_ptr<char[]> file_code;
    uint64_t                handle_id = *pipelineState->GetPointer();

    // Compute Shader
    auto& compute_shader = pDesc2->CS;
    if (compute_shader.BytecodeLength > 0 && compute_shader.pShaderBytecode != nullptr)
    {
        size_t file_size = 0;
        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir,
                handle_id,
                graphics::Dx12ShaderTool::ShaderType::kCompute,
                file_code,
                file_size))
        {
            override_desc.CS.pShaderBytecode = file_code.get();
            override_desc.CS.BytecodeLength  = file_size;
            std::string file_path =
                util::filepath::Join(options_.replace_shader_dir,
                                     graphics::Dx12ShaderTool::MakePipelineShaderFileName(
                                         handle_id, graphics::Dx12ShaderTool::ShaderType::kCompute));
            GFXRECON_LOG_INFO("Replacement compute shader found: %s", file_path.c_str());
        }
    }

    replay_result =
        device->CreateComputePipelineState(&override_desc, *riid.decoded_value, pipelineState->GetHandlePointer());

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreatePipelineState(
    DxObjectInfo*                                                   device_object_info,
    HRESULT                                                         original_result,
    StructPointerDecoder<Decoded_D3D12_PIPELINE_STATE_STREAM_DESC>* pDesc,
    Decoded_GUID                                                    riid,
    HandlePointerDecoder<void*>*                                    ppPipelineState)
{
    GFXRECON_ASSERT(device_object_info != nullptr);
    GFXRECON_ASSERT(device_object_info->object != nullptr);

    auto device = static_cast<ID3D12Device2*>(device_object_info->object);

    auto pDesc2 = pDesc->GetPointer();

    if (!options_.use_cached_psos)
    {
        auto desc = pDesc->GetMetaStructPointer();
        GFXRECON_ASSERT(desc != nullptr);

        if (desc->cached_pso.decoded_value != nullptr)
        {
            desc->cached_pso.decoded_value->pCachedBlob           = nullptr;
            desc->cached_pso.decoded_value->CachedBlobSizeInBytes = 0;
        }
    }

    const bool replace_shaders = (original_result == S_OK) && !options_.replace_shader_dir.empty();

    if (!replace_shaders)
    {
        return device->CreatePipelineState(pDesc2, *riid.decoded_value, ppPipelineState->GetHandlePointer());
    }

    D3D12_PIPELINE_STATE_STREAM_DESC override_desc = *pDesc2;
    std::vector<uint8_t>             stream_copy;

    if ((pDesc2->SizeInBytes > 0) && (pDesc2->pPipelineStateSubobjectStream != nullptr))
    {
        stream_copy.resize(pDesc2->SizeInBytes);

        util::platform::MemoryCopy(
            stream_copy.data(), stream_copy.size(), pDesc2->pPipelineStateSubobjectStream, pDesc2->SizeInBytes);

        override_desc.pPipelineStateSubobjectStream = stream_copy.data();
    }

    std::vector<D3D12_CACHED_PIPELINE_STATE*>                  cached_psos;
    std::vector<graphics::Dx12ShaderTool::PipelineStateShader> pipeline_shaders;
    std::vector<std::unique_ptr<char[]>>                       replacement_codes;

    const uint64_t handle_id = *ppPipelineState->GetPointer();

    bool shader_replaced = false;

    const bool parsed = graphics::Dx12ShaderTool::ForEachPipelineStateStreamShader(
        override_desc,
        [&](const graphics::Dx12ShaderTool::PipelineStateShader& shader) { pipeline_shaders.push_back(shader); },
        [&](D3D12_CACHED_PIPELINE_STATE& cached_pso) { cached_psos.push_back(&cached_pso); });

    if (!parsed)
    {
        GFXRECON_LOG_WARNING("Failed to fully parse the CreatePipelineState pipeline state stream; "
                             "shader replacement was skipped.");

        return device->CreatePipelineState(&override_desc, *riid.decoded_value, ppPipelineState->GetHandlePointer());
    }

    for (const auto& shader : pipeline_shaders)
    {
        if ((shader.bytecode == nullptr) || (shader.bytecode->BytecodeLength == 0) ||
            (shader.bytecode->pShaderBytecode == nullptr))
        {
            continue;
        }

        std::unique_ptr<char[]> replacement_code;
        size_t                  replacement_size = 0;

        if (graphics::Dx12ShaderTool::LoadReplacementPipelineShaderFromDir(
                options_.replace_shader_dir, handle_id, shader.type, replacement_code, replacement_size))
        {
            shader.bytecode->pShaderBytecode = replacement_code.get();
            shader.bytecode->BytecodeLength  = replacement_size;

            replacement_codes.push_back(std::move(replacement_code));

            shader_replaced = true;

            std::string file_path =
                util::filepath::Join(options_.replace_shader_dir,
                                     graphics::Dx12ShaderTool::MakePipelineShaderFileName(handle_id, shader.type));

            GFXRECON_LOG_INFO("Replacement pipeline shader found: %s", file_path.c_str());
        }
    }

    //
    // If shader replacement and cached PSOs are both enabled,
    // the cached PSO blob becomes invalid after shader replacement.
    //
    if (shader_replaced && options_.use_cached_psos)
    {
        GFXRECON_LOG_WARNING("Using cached PSOs and shader replacement enabled during replay "
                             "may cause replay failures, disabling cached PSOs.");

        for (auto* cached_pso : cached_psos)
        {
            cached_pso->pCachedBlob           = nullptr;
            cached_pso->CachedBlobSizeInBytes = 0;
        }
    }

    return device->CreatePipelineState(&override_desc, *riid.decoded_value, ppPipelineState->GetHandlePointer());
}

HRESULT
Dx12ReplayConsumerBase::OverrideSetFullscreenState(DxObjectInfo* swapchain_info,
                                                   HRESULT       original_result,
                                                   BOOL          Fullscreen,
                                                   DxObjectInfo* pTarget)
{
    return arm_features_->SetFullscreenState(swapchain_info, original_result, Fullscreen, pTarget);
}

HRESULT
Dx12ReplayConsumerBase::OverrideGetContainingOutput(DxObjectInfo*                       swapchain_info,
                                                    HRESULT                             original_result,
                                                    HandlePointerDecoder<IDXGIOutput*>* ppOutput)
{
    return arm_features_->GetContainingOutput(swapchain_info, original_result, ppOutput);
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommandList(DxObjectInfo*                device_object_info,
                                                          HRESULT                      original_result,
                                                          UINT                         node_mask,
                                                          D3D12_COMMAND_LIST_TYPE      type,
                                                          DxObjectInfo*                command_allocator_object_info,
                                                          DxObjectInfo*                initial_state_object_info,
                                                          Decoded_GUID                 riid,
                                                          HandlePointerDecoder<void*>* command_list_decoder)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    auto device            = static_cast<ID3D12Device*>(device_object_info->object);
    auto command_allocator = static_cast<ID3D12CommandAllocator*>(command_allocator_object_info->object);

    ID3D12PipelineState* initial_state = nullptr;
    if (initial_state_object_info != nullptr)
    {
        initial_state = static_cast<ID3D12PipelineState*>(initial_state_object_info->object);
    }

    auto replay_result = device->CreateCommandList(node_mask,
                                                   type,
                                                   command_allocator,
                                                   initial_state,
                                                   *riid.decoded_value,
                                                   command_list_decoder->GetHandlePointer());

    if (SUCCEEDED(replay_result) && !command_list_decoder->IsNull())
    {
        auto cmd_list_info              = std::make_unique<D3D12CommandListInfo>();
        cmd_list_info->create_list_type = type;
        cmd_list_info->parent_id        = device_object_info->capture_id;
        SetExtraInfo(command_list_decoder, std::move(cmd_list_info));
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateCommandList1(DxObjectInfo*                device4_object_info,
                                                           HRESULT                      original_result,
                                                           UINT                         node_mask,
                                                           D3D12_COMMAND_LIST_TYPE      type,
                                                           D3D12_COMMAND_LIST_FLAGS     flags,
                                                           Decoded_GUID                 riid,
                                                           HandlePointerDecoder<void*>* command_list1_decoder)
{
    auto device4 = static_cast<ID3D12Device4*>(device4_object_info->object);

    auto replay_result = device4->CreateCommandList1(
        node_mask, type, flags, *riid.decoded_value, command_list1_decoder->GetHandlePointer());

    if (SUCCEEDED(replay_result) && !command_list1_decoder->IsNull())
    {
        auto cmd_list_info              = std::make_unique<D3D12CommandListInfo>();
        cmd_list_info->create_list_type = type;
        cmd_list_info->parent_id        = device4_object_info->capture_id;
        SetExtraInfo(command_list1_decoder, std::move(cmd_list_info));
    }
    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCommandListReset(DxObjectInfo* command_list_object_info,
                                                         HRESULT       original_result,
                                                         DxObjectInfo* allocator_object_info,
                                                         DxObjectInfo* initial_state_object_info)
{
    auto command_list = static_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);
    auto allocator    = static_cast<ID3D12CommandAllocator*>(allocator_object_info->object);

    ID3D12PipelineState* initial_state = nullptr;
    if (initial_state_object_info != nullptr)
    {
        initial_state = static_cast<ID3D12PipelineState*>(initial_state_object_info->object);
    }

    HRESULT replay_result = command_list->Reset(allocator, initial_state);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info, GetCurrentBlockIndex(), format::ApiCall_ID3D12GraphicsCommandList_Reset);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->Reset(command_set.allocator, initial_state);
        }
    }

    auto command_list_extra_info                         = GetExtraInfo<D3D12CommandListInfo>(command_list_object_info);
    command_list_extra_info->requires_sync_after_execute = false;
    command_list_extra_info->pending_resource_states.clear();

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessCommandListReset(command_list_object_info);
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::OverrideCopyResource(DxObjectInfo* command_list_object_info,
                                                  DxObjectInfo* dst_resource_object_info,
                                                  DxObjectInfo* src_resource_object_info)
{
    auto command_list = static_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);
    auto dst_resource = static_cast<ID3D12Resource*>(dst_resource_object_info->object);
    auto src_resource = static_cast<ID3D12Resource*>(src_resource_object_info->object);
    command_list->CopyResource(dst_resource, src_resource);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info, GetCurrentBlockIndex(), format::ApiCall_ID3D12GraphicsCommandList_CopyResource);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->CopyResource(dst_resource, src_resource);
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessCopyResource(
            command_list_object_info, dst_resource_object_info, src_resource_object_info);
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideSerialize(DxObjectInfo*            replay_object,
                                                  HRESULT                  return_value,
                                                  PointerDecoder<uint8_t>* pData,
                                                  SIZE_T                   DataSizeInBytes)
{
    assert((replay_object != nullptr) && (replay_object->object != nullptr));
    auto replay_library     = static_cast<ID3D12PipelineLibrary*>(replay_object->object);
    auto library_extra_info = GetExtraInfo<D3D12PipelineLibraryInfo>(replay_object);

    SIZE_T adjusted_size = DataSizeInBytes;
    if (library_extra_info != nullptr)
    {
        library_extra_info->serialized_size = replay_library->GetSerializedSize();
        adjusted_size                       = std::max(adjusted_size, library_extra_info->serialized_size);
    }

    if (!pData->IsNull() && pData->GetOutputPointer())
    {
        if (adjusted_size > DataSizeInBytes)
        {
            GFXRECON_LOG_DEBUG("Size mismatch for object_id %" PRIu64
                               ": serialized_size (%zu) != DataSizeInBytes (%zu), due "
                               "to cross-GPU difference.",
                               replay_object->capture_id,
                               adjusted_size,
                               DataSizeInBytes);
            pData->AllocateOutputData(adjusted_size);
        }

        return replay_library->Serialize(pData->GetOutputPointer(), adjusted_size);
    }
    else
    {
        GFXRECON_LOG_ERROR("pData is null or not allocated for object_id %" PRIu64, replay_object->capture_id);
        return E_FAIL;
    }
}

void Dx12ReplayConsumerBase::OverrideCopyBufferRegion(DxObjectInfo* command_list_object_info,
                                                      DxObjectInfo* dst_buffer_object_info,
                                                      UINT64        dst_offset,
                                                      DxObjectInfo* src_buffer_object_info,
                                                      UINT64        src_offset,
                                                      UINT64        num_bytes)
{
    auto command_list = static_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);
    auto dst_buffer   = static_cast<ID3D12Resource*>(dst_buffer_object_info->object);
    auto src_buffer   = static_cast<ID3D12Resource*>(src_buffer_object_info->object);
    command_list->CopyBufferRegion(dst_buffer, dst_offset, src_buffer, src_offset, num_bytes);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList_CopyBufferRegion);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->CopyBufferRegion(dst_buffer, dst_offset, src_buffer, src_offset, num_bytes);
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessCopyBufferRegion(command_list_object_info,
                                                            dst_buffer_object_info,
                                                            dst_offset,
                                                            src_buffer_object_info,
                                                            src_offset,
                                                            num_bytes);
    }
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateCommandSignature(
    DxObjectInfo*                                               device_object_info,
    HRESULT                                                     original_result,
    StructPointerDecoder<Decoded_D3D12_COMMAND_SIGNATURE_DESC>* desc_decoder,
    DxObjectInfo*                                               root_signature_object_info,
    Decoded_GUID                                                riid,
    HandlePointerDecoder<void*>*                                command_signature_decoder)
{
    GFXRECON_UNREFERENCED_PARAMETER(original_result);

    auto        device = static_cast<ID3D12Device*>(device_object_info->object);
    const auto* desc   = desc_decoder->GetPointer();

    ID3D12RootSignature* root_signature = nullptr;
    if (root_signature_object_info != nullptr)
    {
        root_signature = static_cast<ID3D12RootSignature*>(root_signature_object_info->object);
    }

    auto replay_result = device->CreateCommandSignature(
        desc, root_signature, *riid.decoded_value, command_signature_decoder->GetHandlePointer());

    if (SUCCEEDED(replay_result) && !command_signature_decoder->IsNull())
    {
        SetExtraInfo(command_signature_decoder, std::make_unique<D3D12CommandSignatureInfo>());

        if (resource_value_mapper_ != nullptr)
        {
            resource_value_mapper_->PostProcessCreateCommandSignature(command_signature_decoder, desc);
        }
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::OverrideExecuteIndirect(DxObjectInfo* command_list_object_info,
                                                     DxObjectInfo* command_signature_object_info,
                                                     UINT          max_command_count,
                                                     DxObjectInfo* argument_buffer_object_info,
                                                     UINT64        argument_buffer_offset,
                                                     DxObjectInfo* count_buffer_object_info,
                                                     UINT64        count_buffer_offset)
{
    auto command_list      = static_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);
    auto command_signature = static_cast<ID3D12CommandSignature*>(command_signature_object_info->object);
    auto argument_buffer   = static_cast<ID3D12Resource*>(argument_buffer_object_info->object);

    ID3D12Resource* count_buffer = nullptr;
    if (count_buffer_object_info != nullptr)
    {
        count_buffer = static_cast<ID3D12Resource*>(count_buffer_object_info->object);
    }

    command_list->ExecuteIndirect(command_signature,
                                  max_command_count,
                                  argument_buffer,
                                  argument_buffer_offset,
                                  count_buffer,
                                  count_buffer_offset);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets =
            dump_resources_->GetCommandListsForDumpResources(command_list_object_info,
                                                             GetCurrentBlockIndex(),
                                                             format::ApiCall_ID3D12GraphicsCommandList_ExecuteIndirect);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->ExecuteIndirect(command_signature,
                                              max_command_count,
                                              argument_buffer,
                                              argument_buffer_offset,
                                              count_buffer,
                                              count_buffer_offset);
        }
    }

    auto command_list_extra_info                         = GetExtraInfo<D3D12CommandListInfo>(command_list_object_info);
    command_list_extra_info->requires_sync_after_execute = true;

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessExecuteIndirect(command_list_object_info,
                                                           command_signature_object_info,
                                                           max_command_count,
                                                           argument_buffer_object_info,
                                                           argument_buffer_offset,
                                                           count_buffer_object_info,
                                                           count_buffer_offset);
    }

    ei_workload_ = true;
}

void Dx12ReplayConsumerBase::OverrideBuildRaytracingAccelerationStructure(
    DxObjectInfo*                                                                     command_list4_object_info,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC>* desc,
    UINT                                                                              num_post_build_info_descs,
    StructPointerDecoder<Decoded_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC>* post_build_info_descs)
{
    GFXRECON_ASSERT(command_list4_object_info != nullptr);
    GFXRECON_ASSERT(command_list4_object_info->object != nullptr);

    auto command_list4 = static_cast<ID3D12GraphicsCommandList4*>(command_list4_object_info->object);

    auto accel_struct_builder = GetAccelerationStructureBuilder(command_list4_object_info);
    if (support_memory_allocator_ && (accel_struct_builder != nullptr))
    {
        auto command_list_id = command_list4_object_info->capture_id;
        accel_struct_builder->PreBuildRaytracingAccelerationStructure(
            command_list_id, command_list4, desc->GetPointer());
    }

    command_list4->BuildRaytracingAccelerationStructure(
        desc->GetPointer(), num_post_build_info_descs, post_build_info_descs->GetPointer());

    if (options_.sync_queue_submissions)
    {
        D3D12_RESOURCE_BARRIER uav_barrier = {};
        uav_barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uav_barrier.UAV.pResource          = nullptr;
        command_list4->ResourceBarrier(1, &uav_barrier);
    }

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list4_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure);
        for (auto& command_set : dump_command_sets)
        {
            graphics::dx12::ID3D12GraphicsCommandList4ComPtr command_list4;
            command_set.list->QueryInterface(IID_PPV_ARGS(&command_list4));
            command_list4->BuildRaytracingAccelerationStructure(
                desc->GetPointer(), num_post_build_info_descs, post_build_info_descs->GetPointer());
        }
    }

    auto command_list_extra_info = GetExtraInfo<D3D12CommandListInfo>(command_list4_object_info);
    command_list_extra_info->requires_sync_after_execute = true;

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessBuildRaytracingAccelerationStructure(command_list4_object_info, desc);
    }

    dxr_workload_ = true;
}

void Dx12ReplayConsumerBase::OverrideGetRaytracingAccelerationStructurePrebuildInfo(
    DxObjectInfo*                                                                        device5_object_info,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>*  desc_decoder,
    StructPointerDecoder<Decoded_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO>* info_decoder)
{
    auto device5 = static_cast<ID3D12Device5*>(device5_object_info->object);

    auto desc         = desc_decoder->GetPointer();
    auto capture_info = info_decoder->GetPointer();

    const UINT64 capture_result_data_max_size     = capture_info->ResultDataMaxSizeInBytes;
    const UINT64 capture_scratch_data_size        = capture_info->ScratchDataSizeInBytes;
    const UINT64 capture_update_scratch_data_size = capture_info->UpdateScratchDataSizeInBytes;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO replay_info = {};
    device5->GetRaytracingAccelerationStructurePrebuildInfo(desc, &replay_info);

    auto accel_struct_builder = GetAccelerationStructureBuilder(device5_object_info);
    if (support_memory_allocator_ && (accel_struct_builder != nullptr))
    {
        return;
    }

    if ((capture_result_data_max_size == 0) && (capture_scratch_data_size == 0))
    {
        return;
    }

    if (capture_result_data_max_size < replay_info.ResultDataMaxSizeInBytes)
    {
        GFXRECON_LOG_WARNING_ONCE(
            "Detected different Acceleration Structure size requirements (ResultDataMaxSizeInBytes) "
            "between capture (%" PRIu64 ") and replay (%" PRIu64
            "). Please capture on the same driver; replay may fail.",
            capture_result_data_max_size,
            replay_info.ResultDataMaxSizeInBytes);
    }

    if (capture_scratch_data_size < replay_info.ScratchDataSizeInBytes)
    {
        GFXRECON_LOG_WARNING_ONCE(
            "Detected different Acceleration Structure size requirements (ScratchDataSizeInBytes) "
            "between capture (%" PRIu64 ") and replay (%" PRIu64
            "). Please capture on the same driver; replay may fail.",
            capture_scratch_data_size,
            replay_info.ScratchDataSizeInBytes);
    }

    if (capture_update_scratch_data_size < replay_info.UpdateScratchDataSizeInBytes)
    {
        GFXRECON_LOG_WARNING_ONCE("Detected different Acceleration Structure size requirements "
                                  "(UpdateScratchDataSizeInBytes) between capture (%" PRIu64 ") and replay (%" PRIu64
                                  "). Please capture on the same driver; replay may fail.",
                                  capture_update_scratch_data_size,
                                  replay_info.UpdateScratchDataSizeInBytes);
    }
}

LPVOID Dx12ReplayConsumerBase::OverrideGetBufferPointer(DxObjectInfo* replay_object, UINT64 original_result)
{
    assert((replay_object != nullptr) && (replay_object->object != nullptr));
    auto replay_result = reinterpret_cast<ID3D10Blob*>(replay_object->object)->GetBufferPointer();
    auto replay_size   = reinterpret_cast<ID3D10Blob*>(replay_object->object)->GetBufferSize();

    if ((original_result != 0) && (replay_result != nullptr))
    {
        if (latest_root_signature_blob_datas_.has_value())
        {
            auto& blob_data_copy = latest_root_signature_blob_datas_.value().second;
            if (blob_data_copy.size() != replay_size)
            {
                blob_data_copy.resize(replay_size);
                util::platform::MemoryCopy(blob_data_copy.data(), replay_size, replay_result, replay_size);
            }
        }
    }

    return replay_result;
}

SIZE_T Dx12ReplayConsumerBase::OverrideGetBufferSize(DxObjectInfo* replay_object, UINT64 original_result)
{
    assert((replay_object != nullptr) && (replay_object->object != nullptr));
    auto replay_result  = reinterpret_cast<ID3D10Blob*>(replay_object->object)->GetBufferSize();
    auto replay_pointer = reinterpret_cast<ID3D10Blob*>(replay_object->object)->GetBufferPointer();

    if ((original_result != 0) && (replay_result != 0) && (replay_pointer != 0))
    {
        latest_root_signature_blob_datas_.reset();
        uint8_t*             blob_data_copy = reinterpret_cast<uint8_t*>(replay_pointer);
        std::vector<uint8_t> blob_datas(blob_data_copy, blob_data_copy + replay_result);
        latest_root_signature_blob_datas_ = std::make_pair(original_result, blob_datas);
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateRootSignature(DxObjectInfo*            device_object_info,
                                                            HRESULT                  original_result,
                                                            UINT                     node_mask,
                                                            PointerDecoder<uint8_t>* blob_with_root_signature_decoder,
                                                            SIZE_T                   blob_length_in_bytes,
                                                            Decoded_GUID             riid,
                                                            HandlePointerDecoder<void*>* root_signature_decoder)
{
    HRESULT replay_result = E_UNEXPECTED;
    bool    is_complete   = false;

    std::vector<uint8_t> blob_with_root_signature;
    if (latest_root_signature_blob_datas_.has_value())
    {
        if (latest_root_signature_blob_datas_.value().first == blob_length_in_bytes)
        {
            blob_with_root_signature = latest_root_signature_blob_datas_.value().second;
        }
    }

    uint8_t* blob_data       = blob_with_root_signature_decoder->GetPointer();
    SIZE_T   blob_data_bytes = blob_length_in_bytes;
    if (!blob_with_root_signature.empty())
    {
        blob_data       = blob_with_root_signature.data();
        blob_data_bytes = blob_with_root_signature.size();
    }

    if (blob_data_bytes != blob_length_in_bytes)
    {
        GFXRECON_LOG_WARNING(
            "Detected different Root Signature size requirements between capture (%zu) and replay (%zu). "
            "Please capture on the same driver; replay may fail.",
            blob_length_in_bytes,
            blob_data_bytes);
    }

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        is_complete = dump_resources_->CreateRootSignature(device_object_info,
                                                           replay_result,
                                                           node_mask,
                                                           blob_with_root_signature_decoder,
                                                           blob_length_in_bytes,
                                                           riid,
                                                           root_signature_decoder);
    }
    if (!is_complete)
    {
        auto device   = static_cast<ID3D12Device*>(device_object_info->object);
        replay_result = device->CreateRootSignature(
            node_mask, blob_data, blob_data_bytes, *riid.decoded_value, root_signature_decoder->GetHandlePointer());
    }

    if (SUCCEEDED(replay_result) && !root_signature_decoder->IsNull())
    {
        SetExtraInfo(root_signature_decoder, std::make_unique<D3D12RootSignatureInfo>());

        if (resource_value_mapper_ != nullptr)
        {
            // TODO: modified signature
            resource_value_mapper_->PostProcessCreateRootSignature(
                blob_with_root_signature_decoder, blob_length_in_bytes, root_signature_decoder);
        }
    }

    return replay_result;
}

HRESULT Dx12ReplayConsumerBase::OverrideOpenSharedHandle(DxObjectInfo*                device_object_info,
                                                         HRESULT                      original_result,
                                                         uint64_t                     NTHandle,
                                                         Decoded_GUID                 riid,
                                                         HandlePointerDecoder<void*>* ppvObj)
{
    // Calls that failed at capture or have no output pointer cannot produce a replay object.
    // Preserve their captured results without resolving, opening, or substituting a handle.
    if (FAILED(original_result) || ppvObj->IsNull())
    {
        return original_result;
    }

    auto  device        = static_cast<ID3D12Device*>(device_object_info->object);
    auto  in_NTHandle   = static_cast<HANDLE>(PreProcessExternalObject(
        NTHandle, format::ApiCallId::ApiCall_ID3D12Device_OpenSharedHandle, "ID3D12Device_OpenSharedHandle"));
    auto& riid_value    = *riid.decoded_value;
    auto  out_hp_ppvObj = ppvObj->GetHandlePointer();

    const bool replay_handle_available = in_NTHandle != nullptr;
    HRESULT    replay_result           = E_HANDLE;
    if (replay_handle_available)
    {
        replay_result = device->OpenSharedHandle(in_NTHandle, riid_value, out_hp_ppvObj);
    }

    bool substituted_resource = false;
    if (!replay_handle_available && IsEqualIID(riid_value, __uuidof(ID3D12Resource)))
    {
        replay_result = arm_features_->CreateSharedResourcePlaceholder(device, out_hp_ppvObj);
        if (SUCCEEDED(replay_result))
        {
            substituted_resource = true;
            GFXRECON_LOG_WARNING("ID3D12Device_OpenSharedHandle: the shared NT handle for object %" PRIu64
                                 "could not be resolved at replay (it was likely produced by a process that was "
                                 "not captured); substituting a temporary resource placeholder until GetDesc.",
                                 *ppvObj->GetPointer());
        }
    }

    if (SUCCEEDED(replay_result) && !ppvObj->IsNull())
    {
        if (IsEqualIID(riid_value, __uuidof(ID3D12Resource)) || IsEqualIID(riid_value, __uuidof(ID3D12Resource1)) ||
            IsEqualIID(riid_value, __uuidof(ID3D12Resource2)))
        {
            // For standard resource creation, the resource state would be initilized based on the InitialState
            // parameter. For this case, we don't know what the initial state was so initilize to the common state.
            InitialResourceExtraInfo(device_object_info->capture_id, ppvObj, D3D12_RESOURCE_STATE_COMMON, false);

            if (substituted_resource)
            {
                arm_features_->TrackPlaceholderSharedResource(*ppvObj->GetPointer());
            }
        }
        else if (IsEqualIID(riid_value, __uuidof(ID3D12Fence)) || IsEqualIID(riid_value, __uuidof(ID3D12Fence1)))
        {
            auto fence_info                 = std::make_unique<D3D12FenceInfo>();
            fence_info->last_signaled_value = 0;
            SetExtraInfo(ppvObj, std::move(fence_info));
        }
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Resource_GetDesc(const ApiCallInfo&          call_info,
                                                             DxObjectInfo*               resource_object_info,
                                                             Decoded_D3D12_RESOURCE_DESC return_value,
                                                             D3D12_RESOURCE_DESC         replay_result)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(replay_result);

    arm_features_->OnSharedResourceGetDesc(resource_object_info, return_value.decoded_value);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateSharedHandle(
    const ApiCallInfo&                                  call_info,
    DxObjectInfo*                                       device_object_info,
    HRESULT                                             return_value,
    HRESULT                                             replay_result,
    format::HandleId                                    pObject,
    StructPointerDecoder<Decoded__SECURITY_ATTRIBUTES>* pAttributes,
    DWORD                                               Access,
    WStringDecoder*                                     Name,
    PointerDecoder<uint64_t, void*>*                    pHandle)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(device_object_info);
    GFXRECON_UNREFERENCED_PARAMETER(replay_result);
    GFXRECON_UNREFERENCED_PARAMETER(pAttributes);
    GFXRECON_UNREFERENCED_PARAMETER(Access);
    GFXRECON_UNREFERENCED_PARAMETER(Name);
    GFXRECON_UNREFERENCED_PARAMETER(pHandle);

    if (SUCCEEDED(return_value))
    {
        auto object_info = GetObjectInfo(pObject);
        if ((object_info != nullptr) && (object_info->object != nullptr))
        {
            ID3D12Fence* fence  = nullptr;
            HRESULT      result = static_cast<IUnknown*>(object_info->object)->QueryInterface(IID_PPV_ARGS(&fence));
            if (SUCCEEDED(result) && (fence != nullptr))
            {
                arm_features_->TrackOutgoingSharedFence(pObject);
                fence->Release();
            }
        }
    }
}

HRESULT
Dx12ReplayConsumerBase::OverrideCreateStateObject(DxObjectInfo* device5_object_info,
                                                  HRESULT       original_result,
                                                  StructPointerDecoder<Decoded_D3D12_STATE_OBJECT_DESC>* desc_decoder,
                                                  Decoded_GUID                                           riid_decoder,
                                                  HandlePointerDecoder<void*>* state_object_decoder)
{
    HRESULT replay_result = E_FAIL;

    auto device5 = static_cast<ID3D12Device5*>(device5_object_info->object);

    if (original_result < 0 || options_.replace_shader_dir.empty())
    {
        replay_result = device5->CreateStateObject(
            desc_decoder->GetPointer(), *riid_decoder.decoded_value, state_object_decoder->GetHandlePointer());
    }
    else
    {
        auto original_desc = desc_decoder->GetPointer();
        auto modified_desc = *original_desc;

        struct ShaderReplacementCache
        {
            std::vector<std::unique_ptr<char[]>> codes;
            std::vector<size_t>                  sizes;
        };
        auto     cache     = std::make_shared<ShaderReplacementCache>();
        uint64_t handle_id = *state_object_decoder->GetPointer();

        auto& sub_objects = modified_desc.pSubobjects;
        for (uint32_t i = 0; i < modified_desc.NumSubobjects; i++)
        {
            if ((sub_objects[i].pDesc != nullptr) && (sub_objects[i].Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY))
            {
                auto& dxil_lib =
                    reinterpret_cast<D3D12_DXIL_LIBRARY_DESC*>(const_cast<void*>(sub_objects[i].pDesc))->DXILLibrary;
                std::unique_ptr<char[]> code;
                size_t                  file_size = 0;
                if (graphics::Dx12ShaderTool::LoadReplacementStateObjectDxilLibraryFromDir(
                        options_.replace_shader_dir, handle_id, i, code, file_size))
                {
                    dxil_lib.pShaderBytecode = code.get();
                    dxil_lib.BytecodeLength  = file_size;
                    cache->codes.push_back(std::move(code));
                    cache->sizes.push_back(file_size);
                    std::string file_path = util::filepath::Join(
                        options_.replace_shader_dir,
                        graphics::Dx12ShaderTool::MakeStateObjectDxilLibraryFileName(handle_id, i));
                    GFXRECON_LOG_INFO("Replacement shader found: %s", file_path.c_str());
                }
            }
        }

        replay_result = device5->CreateStateObject(
            &modified_desc, *riid_decoder.decoded_value, state_object_decoder->GetHandlePointer());
    }

    if (SUCCEEDED(replay_result) && !state_object_decoder->IsNull())
    {
        SetExtraInfo(state_object_decoder, std::make_unique<D3D12StateObjectInfo>());

        if (resource_value_mapper_ != nullptr)
        {
            resource_value_mapper_->PostProcessCreateStateObject(state_object_decoder, desc_decoder, nullptr);
        }
    }

    return replay_result;
}

HRESULT
Dx12ReplayConsumerBase::OverrideAddToStateObject(
    DxObjectInfo*                                          device7_object_info,
    HRESULT                                                original_result,
    StructPointerDecoder<Decoded_D3D12_STATE_OBJECT_DESC>* addition_decoder,
    DxObjectInfo*                                          state_object_to_grow_from_object_info,
    Decoded_GUID                                           riid_decoder,
    HandlePointerDecoder<void*>*                           new_state_object_decoder)
{
    GFXRECON_ASSERT(state_object_to_grow_from_object_info != nullptr);

    HRESULT replay_result = E_FAIL;

    auto device7                   = static_cast<ID3D12Device7*>(device7_object_info->object);
    auto state_object_to_grow_from = static_cast<ID3D12StateObject*>(state_object_to_grow_from_object_info->object);

    if (original_result < 0 || options_.replace_shader_dir.empty())
    {
        replay_result = device7->AddToStateObject(addition_decoder->GetPointer(),
                                                  state_object_to_grow_from,
                                                  *riid_decoder.decoded_value,
                                                  new_state_object_decoder->GetHandlePointer());
    }
    else
    {
        auto original_desc = addition_decoder->GetPointer();
        auto modified_desc = *original_desc;

        struct ShaderReplacementCache
        {
            std::vector<std::unique_ptr<char[]>> codes;
            std::vector<size_t>                  sizes;
        };
        auto     cache     = std::make_shared<ShaderReplacementCache>();
        uint64_t handle_id = *new_state_object_decoder->GetPointer();

        auto& sub_objects = modified_desc.pSubobjects;
        for (uint32_t i = 0; i < modified_desc.NumSubobjects; i++)
        {
            if ((sub_objects[i].pDesc != nullptr) && (sub_objects[i].Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY))
            {
                auto& dxil_lib =
                    reinterpret_cast<D3D12_DXIL_LIBRARY_DESC*>(const_cast<void*>(sub_objects[i].pDesc))->DXILLibrary;
                std::unique_ptr<char[]> code;
                size_t                  file_size = 0;
                if (graphics::Dx12ShaderTool::LoadReplacementStateObjectDxilLibraryFromDir(
                        options_.replace_shader_dir, handle_id, i, code, file_size))
                {
                    dxil_lib.pShaderBytecode = code.get();
                    dxil_lib.BytecodeLength  = file_size;
                    cache->codes.push_back(std::move(code));
                    cache->sizes.push_back(file_size);
                    std::string file_path = util::filepath::Join(
                        options_.replace_shader_dir,
                        graphics::Dx12ShaderTool::MakeStateObjectDxilLibraryFileName(handle_id, i));
                    GFXRECON_LOG_INFO("Replacement shader found: %s", file_path.c_str());
                }
            }
        }

        replay_result = device7->AddToStateObject(&modified_desc,
                                                  state_object_to_grow_from,
                                                  *riid_decoder.decoded_value,
                                                  new_state_object_decoder->GetHandlePointer());
    }

    if (SUCCEEDED(replay_result) && !new_state_object_decoder->IsNull())
    {
        SetExtraInfo(new_state_object_decoder, std::make_unique<D3D12StateObjectInfo>());

        if (resource_value_mapper_ != nullptr)
        {
            auto state_object_to_grow_from_extra_info =
                GetExtraInfo<D3D12StateObjectInfo>(state_object_to_grow_from_object_info);
            resource_value_mapper_->PostProcessCreateStateObject(
                new_state_object_decoder, addition_decoder, state_object_to_grow_from_extra_info);
        }
    }

    return replay_result;
}

void Dx12ReplayConsumerBase::OverrideDispatchRays(DxObjectInfo* command_list4_object_info,
                                                  StructPointerDecoder<Decoded_D3D12_DISPATCH_RAYS_DESC>* desc_decoder)
{
    auto command_list4 = static_cast<ID3D12GraphicsCommandList4*>(command_list4_object_info->object);
    command_list4->DispatchRays(desc_decoder->GetPointer());

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list4_object_info, GetCurrentBlockIndex(), format::ApiCall_ID3D12GraphicsCommandList4_DispatchRays);
        for (auto& command_set : dump_command_sets)
        {
            graphics::dx12::ID3D12GraphicsCommandList4ComPtr command_list4;
            command_set.list->QueryInterface(IID_PPV_ARGS(&command_list4));
            command_list4->DispatchRays(desc_decoder->GetPointer());
        }
    }

    auto command_list_extra_info = GetExtraInfo<D3D12CommandListInfo>(command_list4_object_info);
    command_list_extra_info->requires_sync_after_execute = true;

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessDispatchRays(command_list4_object_info, desc_decoder);
    }
}

void Dx12ReplayConsumerBase::OverrideSetPipelineState1(DxObjectInfo* command_list4_object_info,
                                                       DxObjectInfo* state_object_object_info)
{
    GFXRECON_ASSERT(state_object_object_info != nullptr);

    auto command_list4 = static_cast<ID3D12GraphicsCommandList4*>(command_list4_object_info->object);
    auto state_object  = static_cast<ID3D12StateObject*>(state_object_object_info->object);
    command_list4->SetPipelineState1(state_object);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list4_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList4_SetPipelineState1);
        for (auto& command_set : dump_command_sets)
        {
            graphics::dx12::ID3D12GraphicsCommandList4ComPtr command_list4;
            command_set.list->QueryInterface(IID_PPV_ARGS(&command_list4));
            command_list4->SetPipelineState1(state_object);
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessSetPipelineState1(command_list4_object_info, state_object_object_info);
    }
}

void Dx12ReplayConsumerBase::OverrideCopyTextureRegion(
    DxObjectInfo*                                              command_list_object_info,
    StructPointerDecoder<Decoded_D3D12_TEXTURE_COPY_LOCATION>* dst_decoder,
    UINT                                                       dst_x,
    UINT                                                       dst_y,
    UINT                                                       dst_z,
    StructPointerDecoder<Decoded_D3D12_TEXTURE_COPY_LOCATION>* src_decoder,
    StructPointerDecoder<Decoded_D3D12_BOX>*                   src_box_decoder)
{
    GFXRECON_ASSERT(command_list_object_info != nullptr);
    GFXRECON_ASSERT(command_list_object_info->object != nullptr);
    auto command_list = reinterpret_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);

    command_list->CopyTextureRegion(
        dst_decoder->GetPointer(), dst_x, dst_y, dst_z, src_decoder->GetPointer(), src_box_decoder->GetPointer());

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList_CopyTextureRegion);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->CopyTextureRegion(dst_decoder->GetPointer(),
                                                dst_x,
                                                dst_y,
                                                dst_z,
                                                src_decoder->GetPointer(),
                                                src_box_decoder->GetPointer());
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessCopyTextureRegion(
            command_list_object_info, dst_decoder, dst_x, dst_y, dst_z, src_decoder, src_box_decoder);
    }
}

void Dx12ReplayConsumerBase::OverrideIASetIndexBuffer(
    DxObjectInfo* command_list_object_info, StructPointerDecoder<Decoded_D3D12_INDEX_BUFFER_VIEW>* views_decoder)
{
    GFXRECON_ASSERT(command_list_object_info != nullptr);
    GFXRECON_ASSERT(command_list_object_info->object != nullptr);
    auto command_list = reinterpret_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);

    command_list->IASetIndexBuffer(views_decoder->GetPointer());

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList_IASetIndexBuffer);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->IASetIndexBuffer(views_decoder->GetPointer());
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessIASetIndexBuffer(command_list_object_info, views_decoder);
    }
}

void Dx12ReplayConsumerBase::OverrideIASetVertexBuffers(
    DxObjectInfo*                                           command_list_object_info,
    UINT                                                    start_slot,
    UINT                                                    num_views,
    StructPointerDecoder<Decoded_D3D12_VERTEX_BUFFER_VIEW>* views_decoder)
{
    GFXRECON_ASSERT(command_list_object_info != nullptr);
    GFXRECON_ASSERT(command_list_object_info->object != nullptr);
    auto command_list = reinterpret_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);

    command_list->IASetVertexBuffers(start_slot, num_views, views_decoder->GetPointer());

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList_IASetIndexBuffer);
        for (auto& command_set : dump_command_sets)
        {
            command_set.list->IASetVertexBuffers(start_slot, num_views, views_decoder->GetPointer());
        }
    }

    if (resource_value_mapper_ != nullptr)
    {
        resource_value_mapper_->PostProcessIASetVertexBuffers(
            command_list_object_info, start_slot, num_views, views_decoder);
    }
}

void Dx12ReplayConsumerBase::WaitForCommandListExecution(D3D12CommandQueueInfo* queue_info, uint64_t value)
{
    GFXRECON_ASSERT(queue_info->sync_fence != nullptr);

    if (queue_info->sync_fence->GetCompletedValue() < value)
    {
        ResetEvent(queue_info->sync_event);
        queue_info->sync_fence->SetEventOnCompletion(value, queue_info->sync_event);
        WaitForSingleObject(queue_info->sync_event, INFINITE);
    }
}

QueueSyncEventInfo Dx12ReplayConsumerBase::CreateWaitQueueSyncEvent(DxObjectInfo* fence_info, uint64_t value)
{
    return QueueSyncEventInfo{ true, false, fence_info, value, []() {} };
}

QueueSyncEventInfo Dx12ReplayConsumerBase::CreateSignalQueueSyncEvent(DxObjectInfo* fence_info, uint64_t value)
{
    return QueueSyncEventInfo{ false, false, nullptr, 0, [this, fence_info, value]() {
                                  ProcessFenceSignal(fence_info, value);
                              } };
}

QueueSyncEventInfo
Dx12ReplayConsumerBase::CreateWaitForCommandListExecutionQueueSyncEvent(D3D12CommandQueueInfo* queue_info,
                                                                        uint64_t               value)
{
    return QueueSyncEventInfo{ false, false, nullptr, 0, [this, queue_info, value]() {
                                  WaitForCommandListExecution(queue_info, value);
                              } };
}

void Dx12ReplayConsumerBase::ApplyFillMemoryResourceValueCommand(uint64_t       offset,
                                                                 uint64_t       size,
                                                                 const uint8_t* data,
                                                                 uint8_t*       dst_resource_data_ptr)
{
    if (fill_memory_resource_value_info_.expected_block_index != 0)
    {
        if (fill_memory_resource_value_info_.expected_block_index == GetCurrentBlockIndex())
        {
            GFXRECON_ASSERT(fill_memory_resource_value_info_.types.size() ==
                            fill_memory_resource_value_info_.offsets.size())

            for (size_t i = 0; i < fill_memory_resource_value_info_.types.size(); ++i)
            {
                auto value_type   = fill_memory_resource_value_info_.types[i];
                auto value_offset = fill_memory_resource_value_info_.offsets[i];

                uint8_t*       dst_value_ptr = dst_resource_data_ptr + value_offset;
                const uint8_t* src_value_ptr = nullptr;

                if ((value_offset >= offset) && (value_offset + GetResourceValueSize(value_type) <= (offset + size)))
                {
                    // Use the incoming data as the source for mapping the value. This avoids possibly reading data
                    // from an upload buffer.
                    src_value_ptr = data + (value_offset - offset);
                }
                else
                {
                    // If the value was written by multiple fill memory commands (this fill memory command and
                    // any previous commands), then it needs to be read from the resource data.
                    src_value_ptr = dst_value_ptr;
                }

                switch (static_cast<uint8_t>(value_type))
                {
                    case 1:
                    {
                        MapGpuVirtualAddress(dst_value_ptr, src_value_ptr);
                        break;
                    }
                    case 2:
                    {
                        MapGpuDescriptorHandle(dst_value_ptr, src_value_ptr);
                        break;
                    }
                    case 3:
                    {
                        if (!shader_id_map_.Map(dst_value_ptr, src_value_ptr))
                        {
                            GFXRECON_LOG_WARNING_ONCE(
                                "Failed to map shader identifier for optimized DXR replay. Replay may fail.");
                        }
                        break;
                    }
                }
            }

            fill_memory_resource_value_info_.Clear();
        }
        else
        {
            GFXRECON_LOG_ERROR("Unexpected state found for the data required for optimized replay of DXR and/or "
                               "ExecuteIndirect commands. Replay may fail.");
        }
    }
}

void Dx12ReplayConsumerBase::PostReplay()
{
    if (ContainsOptFillMem() == false)
    {
        bool rv_mappings_performed = false;
        if (GetResourceValueMapper() != nullptr)
        {
            rv_mappings_performed = GetResourceValueMapper()->PerformedRvMapping();
        }
        if ((ContainsDxrWorkload() || ContainsEiWorkload()) && rv_mappings_performed)
        {
            GFXRECON_LOG_INFO_ONCE(
                "This capture contains DXR and/or ExecuteIndirect workloads, but has not been optimized.");
        }
        GFXRECON_LOG_INFO_ONCE(
            "Use gfxrecon-optimize to obtain an optimized capture with improved playback performance.");
    }
}

HRESULT
Dx12ReplayConsumerBase::OverrideSetName(DxObjectInfo* replay_object_info, HRESULT original_result, WStringDecoder* Name)
{
    GFXRECON_ASSERT(replay_object_info != nullptr);
    GFXRECON_ASSERT(replay_object_info->object != nullptr);

    HRESULT result = original_result;

    if (options_.override_object_names == false)
    {
        auto object = static_cast<ID3D12Device*>(replay_object_info->object);

        if (object != nullptr)
        {
            result = object->SetName(Name->GetPointer());
        }
    }

    return result;
}

void Dx12ReplayConsumerBase::OverrideExecuteBundle(DxObjectInfo* replay_object_info,
                                                   DxObjectInfo* command_list_object_info)
{
    GFXRECON_ASSERT(replay_object_info != nullptr);
    GFXRECON_ASSERT(replay_object_info->object != nullptr);
    GFXRECON_ASSERT(command_list_object_info != nullptr);
    GFXRECON_ASSERT(command_list_object_info->object != nullptr);

    auto command_list = static_cast<ID3D12GraphicsCommandList*>(command_list_object_info->object);
    reinterpret_cast<ID3D12GraphicsCommandList*>(replay_object_info->object)->ExecuteBundle(command_list);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        dump_resources_->ExecuteBundle(replay_object_info, command_list_object_info, GetCurrentBlockIndex());
    }
}

HRESULT Dx12ReplayConsumerBase::OverrideD3D12CreateVersionedRootSignatureDeserializerFromSubobjectInLibrary(
    HRESULT                          return_value,
    PointerDecoder<uint8_t>*         pSrcData,
    SIZE_T                           SrcDataSizeInBytes,
    WStringDecoder*                  RootSignatureSubobjectName,
    Decoded_GUID                     pRootSignatureDeserializerInterface,
    PointerDecoder<uint64_t, void*>* ppRootSignatureDeserializer)
{
    GFXRECON_LOG_ERROR(
        "Calling unsupported function D3D12CreateVersionedRootSignatureDeserializerFromSubobjectInLibrary");
    return E_NOTIMPL;
}

void Dx12ReplayConsumerBase::OverrideSetProgram(DxObjectInfo* replay_object_info,
                                                StructPointerDecoder<Decoded_D3D12_SET_PROGRAM_DESC>* pDesc)
{
    GFXRECON_LOG_ERROR("Calling unsupported function ID3D12GraphicsCommandList10::SetProgram");
}

void Dx12ReplayConsumerBase::OverrideDispatchGraph(DxObjectInfo* replay_object_info,
                                                   StructPointerDecoder<Decoded_D3D12_DISPATCH_GRAPH_DESC>* pDesc)
{
    GFXRECON_LOG_ERROR("Calling unsupported function ID3D12GraphicsCommandList10::DispatchGraph");
}

HRESULT Dx12ReplayConsumerBase::OverrideCreateMetaCommand(DxObjectInfo*                device5_object_info,
                                                          HRESULT                      original_result,
                                                          Decoded_GUID                 command_Id,
                                                          UINT                         node_mask,
                                                          PointerDecoder<uint8_t>*     parameters_data,
                                                          SIZE_T                       parameters_data_sizeinbytes,
                                                          Decoded_GUID                 riid,
                                                          HandlePointerDecoder<void*>* meta_command)
{
    GFXRECON_ASSERT(device5_object_info != nullptr);
    GFXRECON_ASSERT(device5_object_info->object != nullptr);
    auto device5_obj = reinterpret_cast<ID3D12Device5*>(device5_object_info->object);

    if (parameters_data_sizeinbytes > 0)
    {
        MapMetaCommandParameters(device5_obj,
                                 *command_Id.decoded_value,
                                 D3D12_META_COMMAND_PARAMETER_STAGE_CREATION,
                                 parameters_data->GetPointer(),
                                 parameters_data_sizeinbytes);
    }

    auto replay_result = device5_obj->CreateMetaCommand(*command_Id.decoded_value,
                                                        node_mask,
                                                        parameters_data->GetPointer(),
                                                        parameters_data_sizeinbytes,
                                                        *riid.decoded_value,
                                                        meta_command->GetHandlePointer());
    if (SUCCEEDED(replay_result))
    {
        meta_command_guids_[reinterpret_cast<ID3D12MetaCommand*>(*meta_command->GetHandlePointer())] =
            *command_Id.decoded_value;
    }
    return replay_result;
}

void Dx12ReplayConsumerBase::OverrideInitializeMetaCommand(DxObjectInfo*            command_list4_object_info,
                                                           DxObjectInfo*            meta_command_object_info,
                                                           PointerDecoder<uint8_t>* parameters_data,
                                                           SIZE_T                   parameters_data_sizeinbytes)
{
    GFXRECON_ASSERT(command_list4_object_info != nullptr);
    GFXRECON_ASSERT(command_list4_object_info->object != nullptr);
    auto command_list4_obj = reinterpret_cast<ID3D12GraphicsCommandList4*>(command_list4_object_info->object);

    GFXRECON_ASSERT(meta_command_object_info != nullptr);
    GFXRECON_ASSERT(meta_command_object_info->object != nullptr);
    auto meta_command_obj = reinterpret_cast<ID3D12MetaCommand*>(meta_command_object_info->object);

    auto data_ptr = parameters_data->GetPointer();

    if (parameters_data_sizeinbytes > 0)
    {
        if (meta_command_guids_.find(meta_command_obj) != meta_command_guids_.end())
        {
            MapMetaCommandParameters(graphics::dx12::GetDeviceComPtrFromChild<ID3D12Device5>(meta_command_obj),
                                     meta_command_guids_[meta_command_obj],
                                     D3D12_META_COMMAND_PARAMETER_STAGE_INITIALIZATION,
                                     data_ptr,
                                     parameters_data_sizeinbytes);
        }
        else
        {
            GFXRECON_LOG_ERROR("Meta command GUID not found in meta command GUID map.");
        }
    }

    command_list4_obj->InitializeMetaCommand(meta_command_obj, data_ptr, parameters_data_sizeinbytes);
    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list4_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList4_InitializeMetaCommand);
        for (auto& command_set : dump_command_sets)
        {
            command_list4_obj->InitializeMetaCommand(meta_command_obj, data_ptr, parameters_data_sizeinbytes);
        }
    }
}

void Dx12ReplayConsumerBase::OverrideExecuteMetaCommand(DxObjectInfo*            command_list4_object_info,
                                                        DxObjectInfo*            meta_command_object_info,
                                                        PointerDecoder<uint8_t>* parameters_data,
                                                        SIZE_T                   parameters_data_sizeinbytes)
{
    GFXRECON_ASSERT(command_list4_object_info != nullptr);
    GFXRECON_ASSERT(command_list4_object_info->object != nullptr);
    auto command_list4_obj = reinterpret_cast<ID3D12GraphicsCommandList4*>(command_list4_object_info->object);

    GFXRECON_ASSERT(meta_command_object_info != nullptr);
    GFXRECON_ASSERT(meta_command_object_info->object != nullptr);
    auto meta_command_obj = reinterpret_cast<ID3D12MetaCommand*>(meta_command_object_info->object);

    auto data_ptr = parameters_data->GetPointer();

    if (parameters_data_sizeinbytes > 0)
    {
        if (meta_command_guids_.find(meta_command_obj) != meta_command_guids_.end())
        {
            MapMetaCommandParameters(graphics::dx12::GetDeviceComPtrFromChild<ID3D12Device5>(meta_command_obj),
                                     meta_command_guids_[meta_command_obj],
                                     D3D12_META_COMMAND_PARAMETER_STAGE_EXECUTION,
                                     data_ptr,
                                     parameters_data_sizeinbytes);
        }
        else
        {
            GFXRECON_LOG_ERROR("Meta command GUID not found in meta command GUID map.");
        }
    }

    command_list4_obj->ExecuteMetaCommand(meta_command_obj, parameters_data->GetPointer(), parameters_data_sizeinbytes);
    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        auto dump_command_sets = dump_resources_->GetCommandListsForDumpResources(
            command_list4_object_info,
            GetCurrentBlockIndex(),
            format::ApiCall_ID3D12GraphicsCommandList4_ExecuteMetaCommand);
        for (auto& command_set : dump_command_sets)
        {
            command_list4_obj->ExecuteMetaCommand(meta_command_obj, data_ptr, parameters_data_sizeinbytes);
        }
    }
}

void Dx12ReplayConsumerBase::MapMetaCommandParameters(ID3D12Device5*                     device5,
                                                      const GUID&                        meta_command_guid,
                                                      D3D12_META_COMMAND_PARAMETER_STAGE stage,
                                                      uint8_t*                           parameters_data,
                                                      uint8_t                            parameters_data_sizeinbytes)
{
    GFXRECON_ASSERT(device5 != nullptr);
    GFXRECON_ASSERT(parameters_data != nullptr);
    std::vector<D3D12_META_COMMAND_PARAMETER_DESC> parameter_descs;
    UINT                                           parameter_count = 0;
    auto                                           replay_result =
        device5->EnumerateMetaCommandParameters(meta_command_guid, stage, nullptr, &parameter_count, nullptr);

    if (SUCCEEDED(replay_result) && parameter_count != 0)
    {
        parameter_descs.resize(parameter_count);
        replay_result = device5->EnumerateMetaCommandParameters(
            meta_command_guid, stage, nullptr, &parameter_count, parameter_descs.data());
    }
    if (SUCCEEDED(replay_result))
    {
        UINT data_offset = 0;
        while (data_offset < parameters_data_sizeinbytes)
        {
            parameters_data += data_offset;
            for (auto desc : parameter_descs)
            {
                switch (desc.Type)
                {
                    case D3D12_META_COMMAND_PARAMETER_TYPE::D3D12_META_COMMAND_PARAMETER_TYPE_FLOAT:
                    {
                        data_offset += sizeof(float);
                        break;
                    }
                    case D3D12_META_COMMAND_PARAMETER_TYPE::D3D12_META_COMMAND_PARAMETER_TYPE_UINT64:
                    {
                        data_offset += sizeof(UINT64);
                        break;
                    }
                    case D3D12_META_COMMAND_PARAMETER_TYPE::D3D12_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS:
                    {
                        data_offset += sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
                        MapGpuVirtualAddress(parameters_data + desc.StructureOffset,
                                             parameters_data + desc.StructureOffset);
                        break;
                    }
                    case D3D12_META_COMMAND_PARAMETER_TYPE::
                        D3D12_META_COMMAND_PARAMETER_TYPE_CPU_DESCRIPTOR_HANDLE_HEAP_TYPE_CBV_SRV_UAV:
                    {
                        data_offset += sizeof(D3D12_CPU_DESCRIPTOR_HANDLE);
                        MapCpuDescriptorHandle(parameters_data + desc.StructureOffset,
                                               parameters_data + desc.StructureOffset);
                        break;
                    }
                    case D3D12_META_COMMAND_PARAMETER_TYPE::
                        D3D12_META_COMMAND_PARAMETER_TYPE_GPU_DESCRIPTOR_HANDLE_HEAP_TYPE_CBV_SRV_UAV:
                    {
                        data_offset += sizeof(D3D12_GPU_DESCRIPTOR_HANDLE);
                        MapGpuDescriptorHandle(parameters_data + desc.StructureOffset,
                                               parameters_data + desc.StructureOffset);
                        break;
                    }
                }
            }
        }
    }
    else
    {
        GFXRECON_LOG_ERROR_ONCE("Failed to enumerate meta command parameters.");
    }
}

void Dx12ReplayConsumerBase::TrackConstantBufferViewCreation(
    StructPointerDecoder<Decoded_D3D12_CONSTANT_BUFFER_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);

    heap_extra_info->cbv_srv_uav_infos[DestDescriptor.index].cbv.replay_handle = (*DestDescriptor.decoded_value);
}

void Dx12ReplayConsumerBase::TrackShaderResourceViewCreation(
    format::HandleId                                               pResource,
    StructPointerDecoder<Decoded_D3D12_SHADER_RESOURCE_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);

    DHCbvSrvUavInfo info;
    info.type              = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    auto& srv_info         = info.srv;
    srv_info.resource_id   = pResource;
    srv_info.replay_handle = *DestDescriptor.decoded_value;
    if (pDesc->IsNull())
    {
        srv_info.is_desc_null = true;
        srv_info.subresource_indices.emplace_back(0);
    }
    else
    {
        srv_info.desc         = *(pDesc->GetMetaStructPointer()->decoded_value);
        srv_info.is_desc_null = false;

        if (options_.enable_dump_resources)
        {
            GFXRECON_ASSERT(dump_resources_);
            if (pResource != format::kNullHandleId)
            {
                auto res_obj = GetObjectInfo(pResource);
                GFXRECON_ASSERT(res_obj);
                dump_resources_->GetDescriptorSubresourceIndices(srv_info, res_obj);
            }
        }
    }
    heap_extra_info->cbv_srv_uav_infos[DestDescriptor.index] = std::move(info);
}

void Dx12ReplayConsumerBase::TrackUnorderedAccessViewCreation(
    format::HandleId                                                pResource,
    format::HandleId                                                pCounterResource,
    StructPointerDecoder<Decoded_D3D12_UNORDERED_ACCESS_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                             DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);

    DHCbvSrvUavInfo info;
    info.type                    = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    auto& uav_info               = info.uav;
    uav_info.resource_id         = pResource;
    uav_info.counter_resource_id = pCounterResource;
    uav_info.replay_handle       = *DestDescriptor.decoded_value;
    if (pDesc->IsNull())
    {
        uav_info.is_desc_null = true;
        uav_info.subresource_indices.emplace_back(0);
    }
    else
    {
        uav_info.desc         = *(pDesc->GetMetaStructPointer()->decoded_value);
        uav_info.is_desc_null = false;

        if (options_.enable_dump_resources)
        {
            GFXRECON_ASSERT(dump_resources_);
            if (pResource != format::kNullHandleId)
            {
                auto res_obj = GetObjectInfo(pResource);
                GFXRECON_ASSERT(res_obj);
                dump_resources_->GetDescriptorSubresourceIndices(uav_info, res_obj);
            }
        }
    }
    heap_extra_info->cbv_srv_uav_infos[DestDescriptor.index] = std::move(info);
}

void Dx12ReplayConsumerBase::TrackRenderTargetViewCreation(
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_RENDER_TARGET_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);

    DHRenderTargetViewInfo info;
    info.resource_id   = pResource;
    info.replay_handle = *DestDescriptor.decoded_value;
    if (pDesc->IsNull())
    {
        info.is_desc_null = true;
        info.subresource_indices.emplace_back(0);
    }
    else
    {
        info.desc         = *(pDesc->GetMetaStructPointer()->decoded_value);
        info.is_desc_null = false;

        if (options_.enable_dump_resources)
        {
            GFXRECON_ASSERT(dump_resources_);
            if (pResource != format::kNullHandleId)
            {
                auto res_obj = GetObjectInfo(pResource);
                GFXRECON_ASSERT(res_obj);
                dump_resources_->GetDescriptorSubresourceIndices(info, res_obj);
            }
        }
    }
    heap_extra_info->rtv_infos[DestDescriptor.index] = std::move(info);
}

void Dx12ReplayConsumerBase::TrackDepthStencilViewCreation(
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_DEPTH_STENCIL_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);

    DHDepthStencilViewInfo info;
    info.resource_id   = pResource;
    info.replay_handle = *DestDescriptor.decoded_value;
    if (pDesc->IsNull())
    {
        info.is_desc_null = true;
        info.subresource_indices.emplace_back(0);
    }
    else
    {
        info.desc         = *(pDesc->GetMetaStructPointer()->decoded_value);
        info.is_desc_null = false;

        if (options_.enable_dump_resources)
        {
            GFXRECON_ASSERT(dump_resources_);
            if (pResource != format::kNullHandleId)
            {
                auto res_obj = GetObjectInfo(pResource);
                GFXRECON_ASSERT(res_obj);
                dump_resources_->GetDescriptorSubresourceIndices(info, res_obj);
            }
        }
    }
    heap_extra_info->dsv_infos[DestDescriptor.index] = std::move(info);
}

std::wstring Dx12ReplayConsumerBase::ConstructObjectName(format::HandleId capture_id, format::ApiCallId call_id)
{
    std::wstring object_creator = util::GetDx12CallIdString(call_id);

    std::wstring constructed_name = L"gfxr_obj_";
    constructed_name.append(std::to_wstring(capture_id));
    constructed_name.append(L" (" + object_creator + L")");

    return constructed_name;
}

void Dx12ReplayConsumerBase::PostCall_IDXGIFactory2_GetSharedResourceAdapterLuid(
    const ApiCallInfo&                  call_info,
    DxObjectInfo*                       object_info,
    HRESULT                             capture_return_value,
    HRESULT                             replay_return_value,
    uint64_t                            hResource,
    StructPointerDecoder<Decoded_LUID>* pLuid)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(object_info);
    GFXRECON_UNREFERENCED_PARAMETER(hResource);

    if (SUCCEEDED(capture_return_value) && SUCCEEDED(replay_return_value))
    {
        auto capture_luid = pLuid->GetPointer();
        auto replay_luid  = pLuid->GetOutputPointer();

        GFXRECON_ASSERT((capture_luid != nullptr) && (replay_luid != nullptr));

        AddAdapterLuid(*capture_luid, *replay_luid);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_GetAdapterLuid(const ApiCallInfo&  call_info,
                                                                  DxObjectInfo*       object_info,
                                                                  const Decoded_LUID& capture_return_value,
                                                                  const LUID&         replay_return_value)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(object_info);

    GFXRECON_ASSERT(capture_return_value.decoded_value != nullptr);

    AddAdapterLuid(*capture_return_value.decoded_value, replay_return_value);
}

void Dx12ReplayConsumerBase::PostCall_ApiCall_ID3D12SwapChainAssistant_GetLUID(const ApiCallInfo&  call_info,
                                                                               DxObjectInfo*       object_info,
                                                                               const Decoded_LUID& capture_return_value,
                                                                               const LUID&         replay_return_value)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(object_info);

    GFXRECON_ASSERT(capture_return_value.decoded_value != nullptr);

    AddAdapterLuid(*capture_return_value.decoded_value, replay_return_value);
}

void Dx12ReplayConsumerBase::PreCall_ID3D12GraphicsCommandList_ResourceBarrier(
    const ApiCallInfo&                                    call_info,
    DxObjectInfo*                                         object_info,
    UINT                                                  NumBarriers,
    StructPointerDecoder<Decoded_D3D12_RESOURCE_BARRIER>* pBarriers)
{
    const auto command_list_id = object_info->capture_id;
    auto       extra_info      = GetExtraInfo<D3D12CommandListInfo>(GetObjectInfo(command_list_id));

    auto barriers = pBarriers->GetMetaStructPointer();
    for (uint32_t i = 0; i < NumBarriers; ++i)
    {
        if (barriers[i].decoded_value->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            // It shouldn't change the state here. It should save the AfterState until ExecuteCommandList to change
            // it. It needs to record the code index. The reason is that it needs to know if this ResourceBarrier is
            // before or after the target draw call. For dump resources to set the correct state,
            // it only cares before the target draw call.
            ResourceStatesOrder state;
            state.block_index   = call_info.index;
            state.transition    = *barriers[i].Transition->decoded_value;
            state.barrier_flags = barriers[i].decoded_value->Flags;

            auto it = extra_info->pending_resource_states.find(barriers[i].Transition->pResource);
            if (it == extra_info->pending_resource_states.end())
            {
                std::vector<ResourceStatesOrder> states;
                states.emplace_back(std::move(state));
                extra_info->pending_resource_states.insert(
                    std::pair(barriers[i].Transition->pResource, std::move(states)));
            }
            else
            {
                it->second.emplace_back(std::move(state));
            }
        }
        else if (barriers[i].decoded_value->Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
        {
            GFXRECON_ASSERT(object_info->object != nullptr);
            auto command_list_ptr = reinterpret_cast<ID3D12GraphicsCommandList*>(object_info->object);

            auto accel_struct_builder = GetAccelerationStructureBuilder(object_info);
            if (support_memory_allocator_ && (accel_struct_builder != nullptr))
            {
                accel_struct_builder->PreCmdResourceBarrier(command_list_ptr, barriers[i].UAV->pResource);
            }
        }
        else if (barriers[i].decoded_value->Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
        {
            if (support_memory_allocator_)
            {
                auto device_object = GetObjectInfo(extra_info->parent_id);
                assert(device_object != nullptr);
                auto device_info = GetExtraInfo<D3D12DeviceInfo>(device_object);
                assert(device_info != nullptr);
                auto allocator = device_info->allocator.get();
                assert(allocator != nullptr);

                auto before_id = barriers[i].Aliasing->pResourceBefore;
                auto after_id  = barriers[i].Aliasing->pResourceAfter;
                // If the two resources in the aliasing barrier are not aliasing resource pairs according to the
                // allocator, then it means that they are not actually aliasing each other. In this case, set both
                // resource pointers in the barrier to null to avoid potential issues with the replay resource states
                // being set incorrectly based on the captured resource states.
                if (!allocator->IsAliasingResourcePairs(before_id, after_id))
                {
                    barriers[i].Aliasing->pResourceBefore = format::kNullHandleId;
                    barriers[i].Aliasing->pResourceAfter  = format::kNullHandleId;
                }
                else
                {
                    if ((aliasing_resource_sizes_.count(before_id) == 0) ||
                        (aliasing_resource_sizes_.count(after_id) == 0))
                    {
                        barriers[i].Aliasing->pResourceBefore = format::kNullHandleId;
                        barriers[i].Aliasing->pResourceAfter  = format::kNullHandleId;
                    }
                }
            }
        }
    }
}

void Dx12ReplayConsumerBase::PreCall_ID3D12GraphicsCommandList7_Barrier(
    const ApiCallInfo&                                 call_info,
    DxObjectInfo*                                      object_info,
    UINT32                                             NumBarrierGroups,
    StructPointerDecoder<Decoded_D3D12_BARRIER_GROUP>* pBarrierGroups)
{
    auto barrier_groups = pBarrierGroups->GetPointer();
    for (uint32_t i = 0; i < NumBarrierGroups; ++i)
    {
        if (barrier_groups[i].Type == D3D12_BARRIER_TYPE_BUFFER)
        {
            auto buffer_barriers = const_cast<D3D12_BUFFER_BARRIER*>(barrier_groups[i].pBufferBarriers);
            for (uint32_t j = 0; j < barrier_groups[i].NumBarriers; ++j)
            {
                // The width of the replay resource may be larger than the captured resource, so the size is set to
                // UINT64_MAX to avoid potential problems with the size being too small for the replay resource.
                buffer_barriers[j].Size = UINT64_MAX;
            }
        }
    }
}

void Dx12ReplayConsumerBase::PreCall_ID3D12Device_CreateConstantBufferView(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    StructPointerDecoder<Decoded_D3D12_CONSTANT_BUFFER_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);
    GFXRECON_ASSERT(pDesc != nullptr);
    auto desc = pDesc->GetMetaStructPointer();

    if (desc != nullptr)
    {
        // The decoded D3D12_CONSTANT_BUFFER_VIEW_DESC pointer from pDesc is an optional parameter in the API
        // ID3D12Device::CreateConstantBufferView. In this case, the meta struct pointer returned from the
        // StructPointerDecoder could be null, so check for it.
        DHCbvSrvUavInfo info;
        info.type              = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        info.cbv.captured_desc = *(desc->decoded_value);

        heap_extra_info->cbv_srv_uav_infos[DestDescriptor.index] = std::move(info);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateConstantBufferView(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    StructPointerDecoder<Decoded_D3D12_CONSTANT_BUFFER_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    TrackConstantBufferViewCreation(pDesc, DestDescriptor);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateSampler(
    const ApiCallInfo&                                call_info,
    DxObjectInfo*                                     object_info,
    StructPointerDecoder<Decoded_D3D12_SAMPLER_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE               DestDescriptor)
{
    auto heap_object_info = GetObjectInfo(DestDescriptor.heap_id);
    auto heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(heap_object_info);
    GFXRECON_ASSERT(pDesc != nullptr);
    auto desc = pDesc->GetMetaStructPointer();

    DHSamplerInfo info;
    info.desc                                            = *(desc->decoded_value);
    info.replay_handle                                   = (*DestDescriptor.decoded_value);
    heap_extra_info->sampler_infos[DestDescriptor.index] = std::move(info);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateShaderResourceView(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    format::HandleId                                               pResource,
    StructPointerDecoder<Decoded_D3D12_SHADER_RESOURCE_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    TrackShaderResourceViewCreation(pResource, pDesc, DestDescriptor);
}

void Dx12ReplayConsumerBase::PreCall_ID3D12Device_CreateUnorderedAccessView(
    const ApiCallInfo&                                              call_info,
    DxObjectInfo*                                                   object_info,
    format::HandleId                                                pResource,
    format::HandleId                                                pCounterResource,
    StructPointerDecoder<Decoded_D3D12_UNORDERED_ACCESS_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                             DestDescriptor)
{
    if ((pResource == format::kNullHandleId) || pDesc->IsNull())
    {
        return;
    }

    auto captured_width_iter = resource_buffer_widths_.find(pResource);
    if (captured_width_iter == resource_buffer_widths_.end())
    {
        return;
    }

    auto* uav_meta_desc = pDesc->GetMetaStructPointer();
    if ((uav_meta_desc == nullptr) || (uav_meta_desc->decoded_value == nullptr))
    {
        return;
    }

    auto* uav_desc = uav_meta_desc->decoded_value;
    if ((uav_desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) ||
        ((uav_desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) == 0) || (uav_desc->Buffer.StructureByteStride != 0) ||
        (uav_desc->Buffer.CounterOffsetInBytes != 0) || (uav_desc->Buffer.FirstElement != 0))
    {
        return;
    }

    auto* resource = MapObject<ID3D12Resource>(pResource);
    if (resource == nullptr)
    {
        return;
    }

    const auto resource_desc = resource->GetDesc();
    if (resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        return;
    }

    uint64_t element_size = graphics::dx12::GetPixelByteSize(uav_desc->Format);
    if (element_size == 0)
    {
        return;
    }

    // this should ideally cover a resized DXR buffer with a full raw UAV and confirm that partial or structured UAV
    // descriptors are not changed.
    const uint64_t capture_num_elements = captured_width_iter->second / element_size;
    const uint64_t replay_num_elements  = resource_desc.Width / element_size;
    if ((capture_num_elements == uav_desc->Buffer.NumElements) && (replay_num_elements < capture_num_elements))
    {
        GFXRECON_LOG_DEBUG("Clamping buffer UAV for resource ID %" PRIu64 " from %u to %" PRIu64
                           " elements because replay buffer width (%" PRIu64
                           ") differs from capture buffer width (%" PRIu64 ").",
                           pResource,
                           uav_desc->Buffer.NumElements,
                           replay_num_elements,
                           resource_desc.Width,
                           captured_width_iter->second);
        uav_desc->Buffer.NumElements = static_cast<UINT>(replay_num_elements);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateUnorderedAccessView(
    const ApiCallInfo&                                              call_info,
    DxObjectInfo*                                                   object_info,
    format::HandleId                                                pResource,
    format::HandleId                                                pCounterResource,
    StructPointerDecoder<Decoded_D3D12_UNORDERED_ACCESS_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                             DestDescriptor)
{
    TrackUnorderedAccessViewCreation(pResource, pCounterResource, pDesc, DestDescriptor);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateRenderTargetView(
    const ApiCallInfo&                                           call_info,
    DxObjectInfo*                                                object_info,
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_RENDER_TARGET_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    TrackRenderTargetViewCreation(pResource, pDesc, DestDescriptor);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CreateDepthStencilView(
    const ApiCallInfo&                                           call_info,
    DxObjectInfo*                                                object_info,
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_DEPTH_STENCIL_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    TrackDepthStencilViewCreation(pResource, pDesc, DestDescriptor);
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device15_TryCreateConstantBufferView(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    HRESULT                                                        capture_return_value,
    HRESULT                                                        replay_return_value,
    StructPointerDecoder<Decoded_D3D12_CONSTANT_BUFFER_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    if (SUCCEEDED(capture_return_value))
    {
        TrackConstantBufferViewCreation(pDesc, DestDescriptor);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device15_TryCreateShaderResourceView(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    HRESULT                                                        capture_return_value,
    HRESULT                                                        replay_return_value,
    format::HandleId                                               pResource,
    StructPointerDecoder<Decoded_D3D12_SHADER_RESOURCE_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                            DestDescriptor)
{
    if (SUCCEEDED(capture_return_value))
    {
        TrackShaderResourceViewCreation(pResource, pDesc, DestDescriptor);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device15_TryCreateUnorderedAccessView(
    const ApiCallInfo&                                              call_info,
    DxObjectInfo*                                                   object_info,
    HRESULT                                                         capture_return_value,
    HRESULT                                                         replay_return_value,
    format::HandleId                                                pResource,
    format::HandleId                                                pCounterResource,
    StructPointerDecoder<Decoded_D3D12_UNORDERED_ACCESS_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                             DestDescriptor)
{
    if (SUCCEEDED(capture_return_value))
    {
        TrackUnorderedAccessViewCreation(pResource, pCounterResource, pDesc, DestDescriptor);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device15_TryCreateRenderTargetView(
    const ApiCallInfo&                                           call_info,
    DxObjectInfo*                                                object_info,
    HRESULT                                                      capture_return_value,
    HRESULT                                                      replay_return_value,
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_RENDER_TARGET_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    if (SUCCEEDED(capture_return_value))
    {
        TrackRenderTargetViewCreation(pResource, pDesc, DestDescriptor);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device15_TryCreateDepthStencilView(
    const ApiCallInfo&                                           call_info,
    DxObjectInfo*                                                object_info,
    HRESULT                                                      capture_return_value,
    HRESULT                                                      replay_return_value,
    format::HandleId                                             pResource,
    StructPointerDecoder<Decoded_D3D12_DEPTH_STENCIL_VIEW_DESC>* pDesc,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE                          DestDescriptor)
{
    if (SUCCEEDED(capture_return_value))
    {
        TrackDepthStencilViewCreation(pResource, pDesc, DestDescriptor);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12GraphicsCommandList_OMSetRenderTargets(
    const ApiCallInfo&                                         call_info,
    DxObjectInfo*                                              object_info,
    UINT                                                       NumRenderTargetDescriptors,
    StructPointerDecoder<Decoded_D3D12_CPU_DESCRIPTOR_HANDLE>* pRenderTargetDescriptors,
    BOOL                                                       RTsSingleHandleToDescriptorRange,
    StructPointerDecoder<Decoded_D3D12_CPU_DESCRIPTOR_HANDLE>* pDepthStencilDescriptor)
{
    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        dump_resources_->OMSetRenderTargets(call_info,
                                            object_info,
                                            NumRenderTargetDescriptors,
                                            pRenderTargetDescriptors,
                                            RTsSingleHandleToDescriptorRange,
                                            pDepthStencilDescriptor);
    }
}

void Dx12ReplayConsumerBase::OverrideBeginRenderPass(
    DxObjectInfo*                                                       replay_object_info,
    UINT                                                                NumRenderTargets,
    StructPointerDecoder<Decoded_D3D12_RENDER_PASS_RENDER_TARGET_DESC>* pRenderTargets,
    StructPointerDecoder<Decoded_D3D12_RENDER_PASS_DEPTH_STENCIL_DESC>* pDepthStencil,
    D3D12_RENDER_PASS_FLAGS                                             Flags)
{
    reinterpret_cast<ID3D12GraphicsCommandList4*>(replay_object_info->object)
        ->BeginRenderPass(NumRenderTargets, pRenderTargets->GetPointer(), pDepthStencil->GetPointer(), Flags);

    if (options_.enable_dump_resources)
    {
        GFXRECON_ASSERT(dump_resources_);
        dump_resources_->BeginRenderPass(
            replay_object_info, NumRenderTargets, pRenderTargets, pDepthStencil, Flags, GetCurrentBlockIndex());
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12CommandQueue_ExecuteCommandLists(
    const ApiCallInfo&                        call_info,
    DxObjectInfo*                             object_info,
    UINT                                      NumCommandLists,
    HandlePointerDecoder<ID3D12CommandList*>* ppCommandLists)
{
    for (uint32_t i = 0; i < NumCommandLists; ++i)
    {
        auto commandlist_id          = ppCommandLists->GetPointer()[i];
        auto command_list_extra_info = GetExtraInfo<D3D12CommandListInfo>(GetObjectInfo(commandlist_id));

        for (const auto& pair : command_list_extra_info->pending_resource_states)
        {
            auto resource_object_info = GetObjectInfo(pair.first);
            if (resource_object_info == nullptr)
            {
                GFXRECON_LOG_WARNING("resource id %" PRIu64
                                     " can't found for update state in ExecuteCommandLists. It could be released",
                                     pair.first);
            }
            else
            {
                auto resource_extra_info = GetExtraInfo<D3D12ResourceInfo>(resource_object_info);
                for (auto& state : pair.second)
                {
                    if (state.transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
                    {
                        for (auto& info : resource_extra_info->resource_state_infos)
                        {
                            info.states        = state.transition.StateAfter;
                            info.barrier_flags = state.barrier_flags;
                        }
                    }
                    else
                    {
                        resource_extra_info->resource_state_infos[state.transition.Subresource].states =
                            state.transition.StateAfter;
                        resource_extra_info->resource_state_infos[state.transition.Subresource].barrier_flags =
                            state.barrier_flags;
                    }
                }
            }
        }
        command_list_extra_info->pending_resource_states.clear();
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12CommandQueue_UpdateTileMappings(
    const ApiCallInfo&                                             call_info,
    DxObjectInfo*                                                  object_info,
    format::HandleId                                               pResource,
    UINT                                                           NumResourceRegions,
    StructPointerDecoder<Decoded_D3D12_TILED_RESOURCE_COORDINATE>* pResourceRegionStartCoordinates,
    StructPointerDecoder<Decoded_D3D12_TILE_REGION_SIZE>*          pResourceRegionSizes,
    format::HandleId                                               pHeap,
    UINT                                                           NumRanges,
    PointerDecoder<D3D12_TILE_RANGE_FLAGS>*                        pRangeFlags,
    PointerDecoder<UINT>*                                          pHeapRangeStartOffsets,
    PointerDecoder<UINT>*                                          pRangeTileCounts,
    D3D12_TILE_MAPPING_FLAGS                                       Flags)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(pResource);
    GFXRECON_UNREFERENCED_PARAMETER(NumResourceRegions);
    GFXRECON_UNREFERENCED_PARAMETER(pResourceRegionStartCoordinates);
    GFXRECON_UNREFERENCED_PARAMETER(pResourceRegionSizes);
    GFXRECON_UNREFERENCED_PARAMETER(pHeap);
    GFXRECON_UNREFERENCED_PARAMETER(NumRanges);
    GFXRECON_UNREFERENCED_PARAMETER(pRangeFlags);
    GFXRECON_UNREFERENCED_PARAMETER(pHeapRangeStartOffsets);
    GFXRECON_UNREFERENCED_PARAMETER(pRangeTileCounts);
    GFXRECON_UNREFERENCED_PARAMETER(Flags);

    if ((object_info != nullptr) && (object_info->object != nullptr))
    {
        trim_state_tile_update_queues_.insert(reinterpret_cast<ID3D12CommandQueue*>(object_info->object));
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CopyDescriptors(
    const ApiCallInfo&                                         call_info,
    DxObjectInfo*                                              device_object_info,
    UINT                                                       NumDestDescriptorRanges,
    StructPointerDecoder<Decoded_D3D12_CPU_DESCRIPTOR_HANDLE>* pDestDescriptorRangeStarts,
    PointerDecoder<UINT>*                                      pDestDescriptorRangeSizes,
    UINT                                                       NumSrcDescriptorRanges,
    StructPointerDecoder<Decoded_D3D12_CPU_DESCRIPTOR_HANDLE>* pSrcDescriptorRangeStarts,
    PointerDecoder<UINT>*                                      pSrcDescriptorRangeSizes,
    D3D12_DESCRIPTOR_HEAP_TYPE                                 DescriptorHeapsType)
{
    UINT dest_range_i = 0;
    UINT src_range_i  = 0;
    UINT dest_i       = 0;
    UINT src_i        = 0;

    auto dest_range_sizes = pDestDescriptorRangeSizes->GetPointer();
    auto src_range_sizes  = pSrcDescriptorRangeSizes->GetPointer();

    auto dest_range_starts = pDestDescriptorRangeStarts->GetMetaStructPointer();
    auto src_range_starts  = pSrcDescriptorRangeStarts->GetMetaStructPointer();

    while (dest_range_i < NumDestDescriptorRanges && src_range_i < NumSrcDescriptorRanges)
    {
        auto dest_range_size = (dest_range_sizes != nullptr) ? dest_range_sizes[dest_range_i] : 1;
        auto src_range_size  = (src_range_sizes != nullptr) ? src_range_sizes[src_range_i] : 1;

        auto dest_size = dest_range_size - dest_i;
        auto src_size  = src_range_size - src_i;

        auto copy_size = std::min(dest_size, src_size);

        // DUMPTODO: Test, cleanup, and share with code from CopyDescriptorsSimple
        auto dest_descriptor_info  = dest_range_starts[dest_range_i];
        auto dest_heap_object_info = GetObjectInfo(dest_descriptor_info.heap_id);
        auto dest_heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(dest_heap_object_info);
        auto src_descriptor_info   = src_range_starts[src_range_i];
        auto src_heap_object_info  = GetObjectInfo(src_descriptor_info.heap_id);
        auto src_heap_extra_info   = GetExtraInfo<D3D12DescriptorHeapInfo>(src_heap_object_info);

        for (UINT i = 0; i < copy_size; ++i)
        {
            auto dest_idx = dest_descriptor_info.index + dest_i + i;
            auto src_idx  = src_descriptor_info.index + src_i + i;

            if (src_heap_extra_info->cbv_srv_uav_infos.count(src_idx) > 0)
            {
                dest_heap_extra_info->cbv_srv_uav_infos[dest_idx] = src_heap_extra_info->cbv_srv_uav_infos[src_idx];
            }
            if (src_heap_extra_info->rtv_infos.count(src_idx) > 0)
            {
                dest_heap_extra_info->rtv_infos[dest_idx] = src_heap_extra_info->rtv_infos[src_idx];
            }
            if (src_heap_extra_info->dsv_infos.count(src_idx) > 0)
            {
                dest_heap_extra_info->dsv_infos[dest_idx] = src_heap_extra_info->dsv_infos[src_idx];
            }
        }

        dest_i += copy_size;
        src_i += copy_size;

        if (dest_i == dest_range_size)
        {
            dest_i = 0;
            ++dest_range_i;
        }
        if (src_i == src_range_size)
        {
            src_i = 0;
            ++src_range_i;
        }
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Device_CopyDescriptorsSimple(
    const ApiCallInfo&                  call_info,
    DxObjectInfo*                       device_object_info,
    UINT                                NumDescriptors,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
    Decoded_D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
    D3D12_DESCRIPTOR_HEAP_TYPE          DescriptorHeapsType)
{
    auto dest_heap_object_info = GetObjectInfo(DestDescriptorRangeStart.heap_id);
    auto dest_heap_extra_info  = GetExtraInfo<D3D12DescriptorHeapInfo>(dest_heap_object_info);
    auto src_heap_object_info  = GetObjectInfo(SrcDescriptorRangeStart.heap_id);
    auto src_heap_extra_info   = GetExtraInfo<D3D12DescriptorHeapInfo>(src_heap_object_info);

    for (UINT i = 0; i < NumDescriptors; ++i)
    {
        auto dest_idx = DestDescriptorRangeStart.index + i;
        auto src_idx  = SrcDescriptorRangeStart.index + i;

        if (src_heap_extra_info->cbv_srv_uav_infos.count(src_idx) > 0)
        {
            dest_heap_extra_info->cbv_srv_uav_infos[dest_idx] = src_heap_extra_info->cbv_srv_uav_infos[src_idx];
        }
        if (src_heap_extra_info->rtv_infos.count(src_idx) > 0)
        {
            dest_heap_extra_info->rtv_infos[dest_idx] = src_heap_extra_info->rtv_infos[src_idx];
        }
        if (src_heap_extra_info->dsv_infos.count(src_idx) > 0)
        {
            dest_heap_extra_info->dsv_infos[dest_idx] = src_heap_extra_info->dsv_infos[src_idx];
        }
    }
}

void Dx12ReplayConsumerBase::PreCall_ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
    const ApiCallInfo&                                call_info,
    DxObjectInfo*                                     command_list4_object_info,
    D3D12_GPU_VIRTUAL_ADDRESS                         DestAccelerationStructureData,
    D3D12_GPU_VIRTUAL_ADDRESS                         SourceAccelerationStructureData,
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode)
{
    GFXRECON_ASSERT(command_list4_object_info != nullptr);
    GFXRECON_ASSERT(command_list4_object_info->object != nullptr);

    auto accel_struct_builder = GetAccelerationStructureBuilder(command_list4_object_info);
    if (support_memory_allocator_ && (accel_struct_builder != nullptr))
    {
        auto command_list_id = command_list4_object_info->capture_id;
        accel_struct_builder->VerifyAccelerationStructureSize(
            DestAccelerationStructureData, SourceAccelerationStructureData, 0);
    }
}

void Dx12ReplayConsumerBase::PostCall_ID3D12Object_SetPrivateDataInterface(const ApiCallInfo& call_info,
                                                                           DxObjectInfo*      object_info,
                                                                           HRESULT            original_result,
                                                                           HRESULT            replay_result,
                                                                           Decoded_GUID       guid,
                                                                           format::HandleId   data_object_id)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(replay_result);
    GFXRECON_UNREFERENCED_PARAMETER(guid);

    if (data_object_id == format::kNullHandleId)
    {
        return;
    }

    auto data_object_info = GetObjectInfo(data_object_id);
    if (data_object_info != nullptr)
    {
        ++(data_object_info->ref_count);
    }
}

void Dx12ReplayConsumerBase::PostCall_IDXGIObject_SetPrivateDataInterface(const ApiCallInfo& call_info,
                                                                          DxObjectInfo*      object_info,
                                                                          HRESULT            original_result,
                                                                          HRESULT            replay_result,
                                                                          Decoded_GUID       guid,
                                                                          format::HandleId   unknown_object_id)
{
    GFXRECON_UNREFERENCED_PARAMETER(call_info);
    GFXRECON_UNREFERENCED_PARAMETER(object_info);
    GFXRECON_UNREFERENCED_PARAMETER(original_result);
    GFXRECON_UNREFERENCED_PARAMETER(replay_result);
    GFXRECON_UNREFERENCED_PARAMETER(guid);

    if (unknown_object_id == format::kNullHandleId)
    {
        return;
    }

    auto unknown_object_info = GetObjectInfo(unknown_object_id);
    if (unknown_object_info != nullptr)
    {
        ++(unknown_object_info->ref_count);
    }
}

GFXRECON_END_NAMESPACE(decode)
GFXRECON_END_NAMESPACE(gfxrecon)
