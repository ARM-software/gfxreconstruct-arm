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

#ifndef GFXRECON_DECODE_DX12_REPLAY_CONSUMER_ARM_FEATURES_H
#define GFXRECON_DECODE_DX12_REPLAY_CONSUMER_ARM_FEATURES_H

#include "graphics/dx12_util.h"
#include "generated/generated_dx12_consumer.h"
#include "decode/custom_dx12_struct_decoders_forward.h"
#include "decode/dx12_object_info.h"

#include <unordered_set>

GFXRECON_BEGIN_NAMESPACE(gfxrecon)
GFXRECON_BEGIN_NAMESPACE(decode)

class Dx12ReplayConsumerBase;

class Dx12ReplayConsumerArmFeatures
{
  public:
    Dx12ReplayConsumerArmFeatures(Dx12ReplayConsumerBase* consumer);

    void CheckReplayResult(const char* call_name, HRESULT capture_result, HRESULT replay_result);

    void LogFrameDebugInfo();

    static HRESULT MakeWindowAssociation(IDXGIFactory* factory, HWND window, UINT flags);

    bool SetVirtualSwapchainInitialIndex(DxObjectInfo* swapchain_info, uint32_t capture_index);

    UINT GetVirtualSwapchainCurrentBackBufferIndex(DxObjectInfo* swapchain_info, UINT capture_result);

    void CheckSwapchainSize(IDXGISwapChain*  swapchain,
                            format::HandleId capture_id,
                            uint32_t         requested_width,
                            uint32_t         requested_height);

    HRESULT CreateSwapChain(DxObjectInfo*                                       replay_object_info,
                            HRESULT                                             original_result,
                            DxObjectInfo*                                       device_info,
                            StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC>* desc,
                            HandlePointerDecoder<IDXGISwapChain*>*              swapchain);

    HRESULT
    CreateSwapChainForHwnd(DxObjectInfo*                           replay_object_info,
                           HRESULT                                 original_result,
                           DxObjectInfo*                           device_info,
                           uint64_t                                hwnd_id,
                           DXGI_SWAP_CHAIN_DESC1*                  desc,
                           DXGI_SWAP_CHAIN_FULLSCREEN_DESC*        full_screen_desc,
                           DxObjectInfo*                           restrict_to_output_info,
                           HandlePointerDecoder<IDXGISwapChain1*>* swapchain);

    HRESULT
    CreateSwapChainForComposition(DxObjectInfo*                          replay_object_info,
                                  HRESULT                                original_result,
                                  DxObjectInfo*                          device_info,
                                  DXGI_SWAP_CHAIN_DESC*                  desc,
                                  HandlePointerDecoder<IDXGISwapChain*>* swapchain);

    HRESULT
    CreateSwapChainForComposition(DxObjectInfo*                           replay_object_info,
                                  HRESULT                                 original_result,
                                  DxObjectInfo*                           device_info,
                                  uint64_t                                hwnd_id,
                                  DXGI_SWAP_CHAIN_DESC1*                  desc,
                                  DXGI_SWAP_CHAIN_FULLSCREEN_DESC*        full_screen_desc,
                                  DxObjectInfo*                           restrict_to_output_info,
                                  HandlePointerDecoder<IDXGISwapChain1*>* swapchain);

    HRESULT CreateSwapChainForReplay(DxObjectInfo*                                       replay_object_info,
                                     HRESULT                                             original_result,
                                     DxObjectInfo*                                       device_info,
                                     StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC>* desc,
                                     HandlePointerDecoder<IDXGISwapChain*>*              swapchain);

    HRESULT CreateSwapChainForReplay(DxObjectInfo*                           replay_object_info,
                                     HRESULT                                 original_result,
                                     DxObjectInfo*                           device_info,
                                     uint64_t                                hwnd_id,
                                     uint64_t                                offscreen_hwnd_id,
                                     DXGI_SWAP_CHAIN_DESC1*                  desc,
                                     DXGI_SWAP_CHAIN_FULLSCREEN_DESC*        full_screen_desc,
                                     DxObjectInfo*                           restrict_to_output_info,
                                     HandlePointerDecoder<IDXGISwapChain1*>* swapchain);

    HRESULT CreateSwapChainForCoreWindow(DxObjectInfo*                                        replay_object_info,
                                         HRESULT                                              original_result,
                                         DxObjectInfo*                                        device_info,
                                         StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC1>* desc,
                                         DxObjectInfo*                                        restrict_to_output_info,
                                         HandlePointerDecoder<IDXGISwapChain1*>*              swapchain);

    HRESULT CreateSwapChainForCapturedComposition(DxObjectInfo* replay_object_info,
                                                  HRESULT       original_result,
                                                  DxObjectInfo* device_info,
                                                  StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_DESC1>* desc,
                                                  DxObjectInfo*                           restrict_to_output_info,
                                                  HandlePointerDecoder<IDXGISwapChain1*>* swapchain);

    // Create offscreen swapchain for IDXGIFactory::CreateSwapChain
    HRESULT
    CreateSwapChainForOffscreen(DxObjectInfo*                          replay_object_info,
                                HRESULT                                original_result,
                                DxObjectInfo*                          device_info,
                                DXGI_SWAP_CHAIN_DESC*                  desc,
                                HandlePointerDecoder<IDXGISwapChain*>* swapchain);

    // Create offscreen swapchain for IDXGIFactory2::CreateSwapChainForHwnd,
    // IDXGIFactory2::CreateSwapChainForComposition and IDXGIFactory2::CreateSwapChainForCoreWindow
    HRESULT
    CreateSwapChainForOffscreen(DxObjectInfo*                           replay_object_info,
                                HRESULT                                 original_result,
                                DxObjectInfo*                           device_info,
                                uint64_t                                hwnd_id,
                                DXGI_SWAP_CHAIN_DESC1*                  desc,
                                DXGI_SWAP_CHAIN_FULLSCREEN_DESC*        full_screen_desc,
                                HandlePointerDecoder<IDXGISwapChain1*>* swapchain);

    HRESULT GetFullscreenDesc(DxObjectInfo*                                                  replay_object_info,
                              HRESULT                                                        original_result,
                              StructPointerDecoder<Decoded_DXGI_SWAP_CHAIN_FULLSCREEN_DESC>* pDesc);

    HRESULT GetHwnd(DxObjectInfo* replay_object_info, HRESULT original_result, PointerDecoder<uint64_t, void*>* pHwnd);

    HRESULT
    SetFullscreenState(DxObjectInfo* swapchain_info, HRESULT original_result, BOOL fullscreen, DxObjectInfo* target);

    HRESULT GetContainingOutput(DxObjectInfo*                       swapchain_info,
                                HRESULT                             original_result,
                                HandlePointerDecoder<IDXGIOutput*>* ppOutput);

    void ApplyFillMemoryResourceAddressCommand(uint64_t offset, uint64_t size, const uint8_t* data);

    UINT64 GetTlasPruneMaxPrebuildSize(format::HandleId device_id);

    void SetResourceReplayRequiredSize(DxObjectInfo*                                       replay_object_info,
                                       StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC>*  pDesc,
                                       StructPointerDecoder<Decoded_D3D12_RESOURCE_DESC1>* pDesc1,
                                       D3D12_RESOURCE_STATES                               resource_state,
                                       format::HandleId                                    resource_id);

    HRESULT CreateSharedResourcePlaceholder(ID3D12Device* device, void** out_object);
    void    TrackPlaceholderSharedResource(format::HandleId resource_id);
    void    ForgetPlaceholder(format::HandleId object_id);
    void    TrackOutgoingSharedFence(format::HandleId fence_id);
    bool    IsOutgoingSharedFence(format::HandleId fence_id) const;
    void    OnSharedResourceGetDesc(DxObjectInfo* resource_object_info, const D3D12_RESOURCE_DESC* captured_desc);

  private:
    HRESULT SetSwapchainInfo(DxObjectInfo*    info,
                             IDXGISwapChain*  replay_swapchain,
                             format::HandleId capture_id,
                             Window*          window,
                             uint64_t         hwnd_id,
                             HWND             hwnd,
                             uint32_t         image_count,
                             IUnknown*        queue_iunknown,
                             bool             windowed,
                             bool             windowless = false,
                             bool             offscreen  = false);

    bool RecreateSharedResourcePlaceholder(DxObjectInfo*              resource_object_info,
                                           const D3D12_RESOURCE_DESC& captured_desc);

    bool ReportVideoMemoryBudget(DXGI_QUERY_VIDEO_MEMORY_INFO& local_mem_info,
                                 DXGI_QUERY_VIDEO_MEMORY_INFO& non_local_mem_info);

    Dx12ReplayConsumerBase*              consumer_;
    std::unordered_set<format::HandleId> placeholder_shared_resources_;
    std::unordered_set<format::HandleId> outgoing_shared_fences_;
};
GFXRECON_END_NAMESPACE(decode)
GFXRECON_END_NAMESPACE(gfxrecon)

#endif // GFXRECON_DECODE_DX12_REPLAY_CONSUMER_ARM_FEATURES_H
