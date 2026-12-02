/*
** Copyright (c) 2022 Advanced Micro Devices, Inc. All rights reserved.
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

#include "decode/dx12_object_scanning_consumer.h"

#include "decode/custom_dx12_struct_object_mappers.h"
#include "generated/generated_dx12_struct_object_mappers.h"

#include <algorithm>

GFXRECON_BEGIN_NAMESPACE(gfxrecon)
GFXRECON_BEGIN_NAMESPACE(decode)

void Dx12ObjectScanningConsumer::Process_IUnknown_QueryInterface(const ApiCallInfo&           call_info,
                                                                 format::HandleId             object_id,
                                                                 HRESULT                      return_value,
                                                                 Decoded_GUID                 riid,
                                                                 HandlePointerDecoder<void*>* ppvObject)
{
    if (SUCCEEDED(return_value) && (ppvObject != nullptr) && !ppvObject->IsNull() &&
        (ppvObject->GetPointer() != nullptr))
    {
        AddObjectAlias(object_id, *ppvObject->GetPointer());
    }
}

void Dx12ObjectScanningConsumer::Process_ID3D12Object_SetPrivateDataInterface(const ApiCallInfo& call_info,
                                                                              format::HandleId   object_id,
                                                                              HRESULT            return_value,
                                                                              Decoded_GUID       guid,
                                                                              format::HandleId   pData)
{
    MarkObjectReferenced(pData);
}

void Dx12ObjectScanningConsumer::Process_ID3D12DeviceChild_GetDevice(const ApiCallInfo&           call_info,
                                                                     format::HandleId             object_id,
                                                                     HRESULT                      return_value,
                                                                     Decoded_GUID                 riid,
                                                                     HandlePointerDecoder<void*>* ppvDevice)
{
    MarkObjectReferenced(object_id);
}

void Dx12ObjectScanningConsumer::Process_ID3D12PageableTools_GetAllocation(
    const ApiCallInfo&                                             call_info,
    format::HandleId                                               object_id,
    HRESULT                                                        return_value,
    StructPointerDecoder<Decoded_D3D12_GPU_VIRTUAL_ADDRESS_RANGE>* pAllocation)
{
    MarkObjectReferenced(object_id);
}

void Dx12ObjectScanningConsumer::Process_ID3D12PipelineState_GetCachedBlob(const ApiCallInfo& call_info,
                                                                           format::HandleId   object_id,
                                                                           HRESULT            return_value,
                                                                           HandlePointerDecoder<ID3D10Blob*>* ppBlob)
{
    MarkObjectReferenced(object_id);
}

void Dx12ObjectScanningConsumer::Process_ID3D12PipelineState1_GetRootSignature(
    const ApiCallInfo&           call_info,
    format::HandleId             object_id,
    HRESULT                      return_value,
    Decoded_GUID                 riid,
    HandlePointerDecoder<void*>* ppvRootSignature)
{
    MarkObjectReferenced(object_id);
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList_ClearState(const ApiCallInfo& call_info,
                                                                              format::HandleId   object_id,
                                                                              format::HandleId   pPipelineState)
{
    MarkObjectReferenced(pPipelineState);
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList_Reset(const ApiCallInfo& call_info,
                                                                         format::HandleId   object_id,
                                                                         HRESULT            return_value,
                                                                         format::HandleId   pAllocator,
                                                                         format::HandleId   pInitialState)
{
    MarkObjectReferenced(pInitialState);
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device_CreateCommandList(const ApiCallInfo&           call_info,
                                                                        format::HandleId             object_id,
                                                                        HRESULT                      return_value,
                                                                        UINT                         nodeMask,
                                                                        D3D12_COMMAND_LIST_TYPE      type,
                                                                        format::HandleId             pCommandAllocator,
                                                                        format::HandleId             pInitialState,
                                                                        Decoded_GUID                 riid,
                                                                        HandlePointerDecoder<void*>* ppCommandList)
{
    MarkObjectReferenced(pInitialState);
}

void Dx12ObjectScanningConsumer::Process_ID3D12PipelineLibrary_StorePipeline(const ApiCallInfo& call_info,
                                                                             format::HandleId   object_id,
                                                                             HRESULT            return_value,
                                                                             WStringDecoder*    pName,
                                                                             format::HandleId   pPipeline)
{
    AddObjectStoreBlock(pPipeline, GetCurrentBlockIndex());
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList_SetPipelineState(const ApiCallInfo& call_info,
                                                                                    format::HandleId   object_id,
                                                                                    format::HandleId   pPipelineState)
{
    MarkObjectReferenced(pPipelineState);
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList4_SetPipelineState1(const ApiCallInfo& call_info,
                                                                                      format::HandleId   object_id,
                                                                                      format::HandleId   pStateObject)
{
    MarkObjectReferenced(pStateObject);
}

void Dx12ObjectScanningConsumer::MarkObjectsReferenced(UINT                                         num_objects,
                                                       const HandlePointerDecoder<ID3D12Pageable*>* pp_objects)
{
    if ((pp_objects != nullptr) && !pp_objects->IsNull() && (pp_objects->GetPointer() != nullptr))
    {
        const format::HandleId* handles = pp_objects->GetPointer();
        const size_t            count   = std::min<size_t>(num_objects, pp_objects->GetLength());
        for (size_t i = 0; i < count; ++i)
        {
            MarkObjectReferenced(handles[i]);
        }
    }
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device_MakeResident(const ApiCallInfo&                     call_info,
                                                                   format::HandleId                       object_id,
                                                                   HRESULT                                return_value,
                                                                   UINT                                   NumObjects,
                                                                   HandlePointerDecoder<ID3D12Pageable*>* ppObjects)
{
    MarkObjectsReferenced(NumObjects, ppObjects);
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device_Evict(const ApiCallInfo&                     call_info,
                                                            format::HandleId                       object_id,
                                                            HRESULT                                return_value,
                                                            UINT                                   NumObjects,
                                                            HandlePointerDecoder<ID3D12Pageable*>* ppObjects)
{
    MarkObjectsReferenced(NumObjects, ppObjects);
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device1_SetResidencyPriority(
    const ApiCallInfo&                        call_info,
    format::HandleId                          object_id,
    HRESULT                                   return_value,
    UINT                                      NumObjects,
    HandlePointerDecoder<ID3D12Pageable*>*    ppObjects,
    PointerDecoder<D3D12_RESIDENCY_PRIORITY>* pPriorities)
{
    MarkObjectsReferenced(NumObjects, ppObjects);
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device3_EnqueueMakeResident(
    const ApiCallInfo&                     call_info,
    format::HandleId                       object_id,
    HRESULT                                return_value,
    D3D12_RESIDENCY_FLAGS                  Flags,
    UINT                                   NumObjects,
    HandlePointerDecoder<ID3D12Pageable*>* ppObjects,
    format::HandleId                       pFenceToSignal,
    UINT64                                 FenceValueToSignal)
{
    MarkObjectsReferenced(NumObjects, ppObjects);
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device_CreateGraphicsPipelineState(
    const ApiCallInfo&                                                call_info,
    format::HandleId                                                  object_id,
    HRESULT                                                           return_value,
    StructPointerDecoder<Decoded_D3D12_GRAPHICS_PIPELINE_STATE_DESC>* pDesc,
    Decoded_GUID                                                      riid,
    HandlePointerDecoder<void*>*                                      ppPipelineState)
{
    if (SUCCEEDED(return_value) && (ppPipelineState != nullptr) && !ppPipelineState->IsNull() &&
        (ppPipelineState->GetPointer() != nullptr))
    {
        AddObjectWithCreator(*ppPipelineState->GetPointer(),
                             GetCurrentBlockIndex(),
                             format::ApiCallId::ApiCall_ID3D12Device_CreateGraphicsPipelineState);
    }
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device_CreateComputePipelineState(
    const ApiCallInfo&                                               call_info,
    format::HandleId                                                 object_id,
    HRESULT                                                          return_value,
    StructPointerDecoder<Decoded_D3D12_COMPUTE_PIPELINE_STATE_DESC>* pDesc,
    Decoded_GUID                                                     riid,
    HandlePointerDecoder<void*>*                                     ppPipelineState)
{
    if (SUCCEEDED(return_value) && (ppPipelineState != nullptr) && !ppPipelineState->IsNull() &&
        (ppPipelineState->GetPointer() != nullptr))
    {
        AddObjectWithCreator(*ppPipelineState->GetPointer(),
                             GetCurrentBlockIndex(),
                             format::ApiCallId::ApiCall_ID3D12Device_CreateComputePipelineState);
    }
}

void Dx12ObjectScanningConsumer::Process_ID3D12Device2_CreatePipelineState(
    const ApiCallInfo&                                              call_info,
    format::HandleId                                                object_id,
    HRESULT                                                         return_value,
    StructPointerDecoder<Decoded_D3D12_PIPELINE_STATE_STREAM_DESC>* pDesc,
    Decoded_GUID                                                    riid,
    HandlePointerDecoder<void*>*                                    ppPipelineState)
{
    if (SUCCEEDED(return_value) && (ppPipelineState != nullptr) && !ppPipelineState->IsNull() &&
        (ppPipelineState->GetPointer() != nullptr))
    {
        AddObjectWithCreator(*ppPipelineState->GetPointer(),
                             GetCurrentBlockIndex(),
                             format::ApiCallId::ApiCall_ID3D12Device2_CreatePipelineState);
    }
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(
    const ApiCallInfo&                                                                         call_info,
    format::HandleId                                                                           object_id,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC>*          pDesc,
    UINT                                                                                       NumPostbuildInfoDescs,
    StructPointerDecoder<Decoded_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC>* pPostbuildInfoDescs)
{
    dxr_workload_ = true;
}

void Dx12ObjectScanningConsumer::ProcessFillMemoryResourceValueCommand(
    const format::FillMemoryResourceValueCommandHeader& command_header, const uint8_t* data)
{
    opt_fillmem_ = true;
}

void Dx12ObjectScanningConsumer::ProcessFillMemoryResourceAddressCommand(
    const format::arm::FillMemoryResourceAddressCommandHeader& command_header, const uint8_t* data)
{
    opt_fillmem_ = true;
}

void Dx12ObjectScanningConsumer::ProcessInitDx12AccelerationStructureCommand(
    const format::InitDx12AccelerationStructureCommandHeader&                           command_header,
    const std::vector<format::InitDx12AccelerationStructureGeometryDesc>&               geometry_descs,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>* build_inputs,
    const uint8_t*                                                                      build_inputs_data)
{
    dxr_workload_ = true;
}

void Dx12ObjectScanningConsumer::ProcessGetDx12AccelerationStructureSizeCommand(
    const format::arm::GetDx12AccelerationStructureSizeCommandHeader&                   command_header,
    StructPointerDecoder<Decoded_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>* input_descs)
{
    dxr_workload_ = true;
}

void Dx12ObjectScanningConsumer::Process_ID3D12GraphicsCommandList_ExecuteIndirect(const ApiCallInfo& call_info,
                                                                                   format::HandleId   object_id,
                                                                                   format::HandleId   pCommandSignature,
                                                                                   UINT               MaxCommandCount,
                                                                                   format::HandleId   pArgumentBuffer,
                                                                                   UINT64 ArgumentBufferOffset,
                                                                                   format::HandleId pCountBuffer,
                                                                                   UINT64           CountBufferOffset)
{
    ei_workload_ = true;
}

GFXRECON_END_NAMESPACE(decode)
GFXRECON_END_NAMESPACE(gfxrecon)
