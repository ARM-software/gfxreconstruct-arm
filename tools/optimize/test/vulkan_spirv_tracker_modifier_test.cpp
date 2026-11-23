/*
** Copyright (c) 2026 LunarG, Inc.
** Copyright (c) 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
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
#include <catch2/catch.hpp>

#include "vulkan_spirv_tracker_modifier.h"

#include "decode/decode_allocator.h"
#include "encode/parameter_encoder.h"
#include "encode/struct_pointer_encoder.h"

#include <cstring>

GFXRECON_BEGIN_NAMESPACE(gfxrecon)
GFXRECON_BEGIN_NAMESPACE(decode)

class SpirvTrackerFixture
{
    DecoderAllocGuard<true> allocator_guard;

  public:
    void CreateCommandPool(format::HandleId pool)
    {
        VkCommandPoolCreateInfo info{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        args::CreateCommandPool create{};
        create.device = device;
        DecodeStruct(create.pCreateInfo, info);
        DecodeHandle(create.pCommandPool, pool);
        tracker.Process_vkCreateCommandPool(NextCall(), create);
    }

    void AllocateCommandBuffer(format::HandleId pool, format::HandleId command_buffer)
    {
        VkCommandBufferAllocateInfo info{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        info.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        args::AllocateCommandBuffers allocate{};
        allocate.device = device;
        DecodeStruct(allocate.pAllocateInfo, info);
        allocate.pAllocateInfo.GetMetaStructPointer()->commandPool = pool;
        DecodeHandle(allocate.pCommandBuffers, command_buffer);
        tracker.Process_vkAllocateCommandBuffers(NextCall(), allocate);
    }

    void Begin(format::HandleId command_buffer)
    {
        VkCommandBufferBeginInfo info{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        args::BeginCommandBuffer begin{};
        begin.commandBuffer = command_buffer;
        DecodeStruct(begin.pBeginInfo, info);
        tracker.Process_vkBeginCommandBuffer(NextCall(), begin);
    }

    void EndAndSubmit(format::HandleId command_buffer)
    {
        args::EndCommandBuffer end{};
        end.commandBuffer = command_buffer;
        tracker.Process_vkEndCommandBuffer(NextCall(), end);
        Submit(command_buffer);
    }

    void Submit(format::HandleId command_buffer)
    {
        VkSubmitInfo info{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        info.commandBufferCount = 1;
        args::QueueSubmit submit{};
        submit.queue       = queue;
        submit.submitCount = 1;
        Decode(submit.pSubmits, [&](auto& encoder) { encode::EncodeStructArray(&encoder, &info, 1); });
        Decode(submit.pSubmits.GetMetaStructPointer()->pCommandBuffers,
               [&](auto& encoder) { encoder.EncodeHandleIdArray(&command_buffer, 1); });
        tracker.Process_vkQueueSubmit(NextCall(), submit);
    }

    void CreateBuffer(format::HandleId buffer, VkBufferUsageFlags usage, VkDeviceAddress address = 0)
    {
        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size  = 4096;
        info.usage = usage;
        args::CreateBuffer create{};
        create.device = device;
        DecodeStruct(create.pCreateInfo, info);
        DecodeHandle(create.pBuffer, buffer);
        tracker.Process_vkCreateBuffer(NextCall(), create);

        if (address != 0)
        {
            VkBufferDeviceAddressInfo    address_info{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
            args::GetBufferDeviceAddress get_address{};
            get_address.device = device;
            get_address.result = address;
            DecodeStruct(get_address.pInfo, address_info);
            get_address.pInfo.GetMetaStructPointer()->buffer = buffer;
            tracker.Process_vkGetBufferDeviceAddress(NextCall(), get_address);
        }
    }

    void CreateAccelerationStructure(format::HandleId               as,
                                     format::HandleId               backing_buffer,
                                     VkAccelerationStructureTypeKHR type,
                                     VkDeviceAddress                address = 0)
    {
        CreateBuffer(backing_buffer,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        VkAccelerationStructureCreateInfoKHR info{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        info.type = type;
        info.size = 4096;
        args::CreateAccelerationStructureKHR create{};
        create.device = device;
        DecodeStruct(create.pCreateInfo, info);
        create.pCreateInfo.GetMetaStructPointer()->buffer = backing_buffer;
        DecodeHandle(create.pAccelerationStructure, as);
        tracker.Process_vkCreateAccelerationStructureKHR(NextCall(), create);

        if (address != 0)
        {
            VkAccelerationStructureDeviceAddressInfoKHR address_info{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
            };
            args::GetAccelerationStructureDeviceAddressKHR get_address{};
            get_address.device = device;
            get_address.result = address;
            DecodeStruct(get_address.pInfo, address_info);
            get_address.pInfo.GetMetaStructPointer()->accelerationStructure = as;
            tracker.Process_vkGetAccelerationStructureDeviceAddressKHR(NextCall(), get_address);
        }
    }

    void RecordTlasBuild(format::HandleId command_buffer, format::HandleId tlas, VkDeviceAddress instance_address)
    {
        VkAccelerationStructureGeometryKHR geometry{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
        geometry.geometryType             = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        geometry.geometry.instances.data.deviceAddress = instance_address;
        VkAccelerationStructureBuildGeometryInfoKHR info{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
        };
        info.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.geometryCount = 1;
        info.pGeometries   = &geometry;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount                                     = 1;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges[] = { &range };

        args::CmdBuildAccelerationStructuresKHR build{};
        build.commandBuffer = command_buffer;
        build.infoCount     = 1;
        Decode(build.pInfos, [&](auto& encoder) { encode::EncodeStructArray(&encoder, &info, 1); });
        build.pInfos.GetMetaStructPointer()->dstAccelerationStructure = tlas;
        Decode(build.ppBuildRangeInfos, [&](auto& encoder) { encode::EncodeStructArray2D(&encoder, ranges, 1, 1); });
        tracker.Process_vkCmdBuildAccelerationStructuresKHR(NextCall(), build);
    }

    ApiCallInfo RecordInstanceUpload(format::HandleId command_buffer, format::HandleId buffer, VkDeviceAddress blas)
    {
        VkAccelerationStructureInstanceKHR instance{};
        instance.accelerationStructureReference = blas;
        args::CmdUpdateBuffer update{};
        update.commandBuffer = command_buffer;
        update.dstBuffer     = buffer;
        update.dataSize      = sizeof(instance);
        encode::ParameterBuffer  bytes;
        encode::ParameterEncoder encoder(&bytes);
        encoder.EncodeUInt8Array(&instance, sizeof(instance));
        update.pData.DecodeUInt8(bytes.GetData(), bytes.GetDataSize());

        auto call = NextCall();
        tracker.Process_vkCmdUpdateBuffer(call, update);
        return call;
    }

    void CheckUploadFixup(const ApiCallInfo& call,
                          format::HandleId   command_buffer,
                          format::HandleId   expected_blas,
                          VkDeviceAddress    expected_address)
    {
        CAPTURE(call.index, expected_blas, expected_address);
        // Revisit the same source call in the modification pass and inspect its emitted metadata.
        args::CmdUpdateBuffer update{};
        update.commandBuffer = command_buffer;
        tracker.Process_vkCmdUpdateBuffer(call, update);
        std::vector<std::unique_ptr<util::CallModifierBase::NewCallData>> pre_calls;
        tracker.AppendPreCalls(pre_calls);
        REQUIRE(pre_calls.size() == 1);
        REQUIRE(pre_calls.front()->type == util::CallModifierBase::MetaDataCall);

        const auto&                           data = pre_calls.front()->parameter_buffer;
        format::FixDeviceAddressCommandHeader header{};
        format::AddressLocationInfo           location{};
        REQUIRE(data.GetDataSize() == sizeof(header) + sizeof(location));
        std::memcpy(&header, data.GetData(), sizeof(header));
        std::memcpy(&location, data.GetData() + sizeof(header), sizeof(location));
        CHECK(header.meta_header.meta_data_id ==
              format::MakeMetaDataId(format::ApiFamilyId::ApiFamily_Vulkan,
                                     format::MetaDataType::kFixDeviceAddressCommand));
        CHECK(header.relation_id == device);
        CHECK(header.num_of_locations == 1);
        CHECK(location.id == expected_blas);
        CHECK(location.adjusted_address == expected_address);
        CHECK(location.offset_in_memory ==
              offsetof(VkAccelerationStructureInstanceKHR, accelerationStructureReference));
    }

    ApiCallInfo NextCall()
    {
        ApiCallInfo call{};
        call.index = ++call_index;
        return call;
    }

    static constexpr format::HandleId device = 1;
    VulkanSpirvTrackModifier          tracker;

  private:
    template <typename Decoder, typename Encode>
    static void Decode(Decoder& decoder, Encode encode_value)
    {
        encode::ParameterBuffer  bytes;
        encode::ParameterEncoder encoder(&bytes);
        encode_value(encoder);
        REQUIRE(decoder.Decode(bytes.GetData(), bytes.GetDataSize()) == bytes.GetDataSize());
    }

    template <typename Decoder, typename T>
    static void DecodeStruct(Decoder& decoder, const T& value)
    {
        Decode(decoder, [&](auto& encoder) { encode::EncodeStructPtr(&encoder, &value); });
    }

    template <typename Decoder>
    static void DecodeHandle(Decoder& decoder, format::HandleId handle)
    {
        Decode(decoder, [&](auto& encoder) { encoder.EncodeHandleIdPtr(&handle); });
    }

    uint64_t                          call_index = 0;
    static constexpr format::HandleId queue      = 2;
};

TEST_CASE_METHOD(SpirvTrackerFixture,
                 "Resubmitted TLAS builds use the latest instance upload",
                 "[optimizer][spirv-tracker]")
{
    constexpr format::HandleId pool = 3, build_command_buffer = 4, upload_command_buffer = 5, instance_buffer = 6;
    constexpr format::HandleId tlas = 7, first_blas = 8, second_blas = 9;
    constexpr VkDeviceAddress  instance_address = 0x10000, first_address = 0x20000, second_address = 0x30000;
    CreateCommandPool(pool);
    AllocateCommandBuffer(pool, build_command_buffer);
    AllocateCommandBuffer(pool, upload_command_buffer);
    CreateBuffer(instance_buffer,
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                 instance_address);
    CreateAccelerationStructure(tlas, 10, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    CreateAccelerationStructure(first_blas, 11, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, first_address);

    Begin(upload_command_buffer);
    const auto first_upload = RecordInstanceUpload(upload_command_buffer, instance_buffer, first_address);
    EndAndSubmit(upload_command_buffer);

    SECTION("The second BLAS is created before recording the TLAS build")
    {
        CreateAccelerationStructure(second_blas, 12, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, second_address);
        Begin(build_command_buffer);
        RecordTlasBuild(build_command_buffer, tlas, instance_address);
        EndAndSubmit(build_command_buffer);
    }
    SECTION("The second BLAS is created between TLAS build submissions")
    {
        Begin(build_command_buffer);
        RecordTlasBuild(build_command_buffer, tlas, instance_address);
        EndAndSubmit(build_command_buffer);
        CreateAccelerationStructure(second_blas, 12, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, second_address);
    }

    // Replace the instance address, then submit the original TLAS build again.
    Begin(upload_command_buffer);
    const auto second_upload = RecordInstanceUpload(upload_command_buffer, instance_buffer, second_address);
    EndAndSubmit(upload_command_buffer);
    Submit(build_command_buffer);

    tracker.FinalizeAnalysis();
    tracker.PrepareForModificationPass();
    encode::ParameterBuffer output;
    tracker.SetParameterBuffer(&output);
    CheckUploadFixup(first_upload, upload_command_buffer, first_blas, first_address);
    CheckUploadFixup(second_upload, upload_command_buffer, second_blas, second_address);
}
GFXRECON_END_NAMESPACE(decode)
GFXRECON_END_NAMESPACE(gfxrecon)
