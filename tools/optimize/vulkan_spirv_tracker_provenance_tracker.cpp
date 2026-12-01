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
#include <algorithm>

#include "vulkan_spirv_tracker_provenance_tracker.h"

GFXRECON_BEGIN_NAMESPACE(gfxrecon)
GFXRECON_BEGIN_NAMESPACE(decode)

bool ResolveProvenanceRangeToRoot(const ProvenanceInfo&                 provenance,
                                  uint64_t                              offset,
                                  uint64_t                              query_size,
                                  ResolvedRootRange&                    out,
                                  UnresolvedDeviceAddressUseSiteReason& reason)
{
    GFXRECON_ASSERT(query_size > 0);

    const uint64_t query_begin = offset;
    const uint64_t query_end   = query_begin + query_size;
    const auto&    spans       = provenance.spans;

    auto span_iter =
        std::upper_bound(spans.begin(), spans.end(), query_begin, [](uint64_t value, const ProvenanceSpan& span) {
            return value < span.offset;
        });
    if (span_iter == spans.begin())
    {
        reason = UnresolvedDeviceAddressUseSiteReason::UncoveredRange;
        return false;
    }
    --span_iter;

    const ProvenanceSpan& span       = *span_iter;
    const uint64_t        span_begin = span.offset;
    const uint64_t        span_end   = span_begin + span.size;
    if (query_begin >= span_end)
    {
        reason = UnresolvedDeviceAddressUseSiteReason::UncoveredRange;
        return false;
    }
    if (query_end > span_end)
    {
        reason = UnresolvedDeviceAddressUseSiteReason::CrossSpanBoundary;
        return false;
    }

    switch (span.type)
    {
        case ProvenanceRootType::FillMemory:
        case ProvenanceRootType::UpdateBuffer:
        case ProvenanceRootType::PushConstants:
            out.type                = span.type;
            out.root.source_index   = span.root.source_index;
            out.root.payload_offset = span.root.payload_offset + (query_begin - span_begin);
            out.size                = query_size;
            return true;
        default:
            reason = UnresolvedDeviceAddressUseSiteReason::UnsupportedRootType;
            return false;
    }
}

void FlattenProvenanceInfoForSpan(ProvenanceInfo& info, const ProvenanceSpan& write_span)
{
    if (write_span.size == 0)
    {
        return;
    }

    const auto& old_spans = info.spans;

    std::vector<ProvenanceSpan> new_spans;
    new_spans.reserve(old_spans.size() + 2);
    const uint64_t write_begin = write_span.offset;
    const uint64_t write_end   = write_begin + write_span.size;

    size_t span_index = 0;

    // Copy the prefix spans before the write range.
    while (span_index < old_spans.size())
    {
        const ProvenanceSpan& old_span = old_spans[span_index];
        const uint64_t        old_end  = old_span.offset + old_span.size;

        if (old_end > write_begin)
        {
            break;
        }
        ++span_index;
    }
    new_spans.insert(new_spans.end(), old_spans.begin(), old_spans.begin() + span_index);

    // Preserve the left residual of the first overlapped span.
    if (span_index < old_spans.size())
    {
        const ProvenanceSpan& old_span  = old_spans[span_index];
        const uint64_t        old_begin = old_span.offset;
        if (old_begin < write_begin)
        {
            AppendProvenanceSpan(new_spans,
                                 ProvenanceSpan{ old_begin, write_begin - old_begin, old_span.type, old_span.root });
        }
    }

    AppendProvenanceSpan(new_spans, write_span);

    // Discard the overlap window and preserve its right residual, if any.
    while (span_index < old_spans.size() && old_spans[span_index].offset < write_end)
    {
        const ProvenanceSpan& old_span  = old_spans[span_index];
        const uint64_t        old_begin = old_span.offset;
        const uint64_t        old_end   = old_begin + old_span.size;
        ++span_index;

        if (write_end < old_end)
        {
            ProvenanceRootKey right_root = old_span.root;
            right_root.payload_offset += (write_end - old_begin);
            AppendProvenanceSpan(new_spans, { write_end, old_end - write_end, old_span.type, right_root });
            break;
        }
    }

    // Merge the suffix boundary, then copy the remaining canonical suffix.
    if (span_index < old_spans.size())
    {
        AppendProvenanceSpan(new_spans, old_spans[span_index]);
        ++span_index;
        new_spans.insert(new_spans.end(), old_spans.begin() + span_index, old_spans.end());
    }

    info.spans = std::move(new_spans);
}

bool CanMergeProvenanceSpans(const ProvenanceSpan& lhs, const ProvenanceSpan& rhs)
{
    if ((lhs.size == 0) || (rhs.size == 0))
    {
        return false;
    }

    if ((lhs.offset + lhs.size) != rhs.offset)
    {
        return false;
    }

    if ((lhs.type != rhs.type) || (lhs.root.source_index != rhs.root.source_index))
    {
        return false;
    }

    return (lhs.root.payload_offset + lhs.size) == rhs.root.payload_offset;
}

void AppendProvenanceSpan(std::vector<ProvenanceSpan>& spans, const ProvenanceSpan& span)
{
    if (span.size == 0)
    {
        return;
    }

    if (!spans.empty() && CanMergeProvenanceSpans(spans.back(), span))
    {
        spans.back().size += span.size;
        return;
    }

    spans.push_back(span);
}

void ClearProvenanceInfoRange(ProvenanceInfo& info, uint64_t offset, uint64_t size)
{
    if (size == 0)
    {
        return;
    }

    const auto&                 old_spans = info.spans;
    std::vector<ProvenanceSpan> new_spans;
    new_spans.reserve(old_spans.size());

    const uint64_t clear_begin = offset;
    const uint64_t clear_end   = clear_begin + size;

    for (const auto& span : old_spans)
    {
        const uint64_t old_begin = span.offset;
        const uint64_t old_end   = old_begin + span.size;

        if (old_end <= clear_begin || old_begin >= clear_end)
        {
            AppendProvenanceSpan(new_spans, span);
            continue;
        }

        if (old_begin < clear_begin)
        {
            AppendProvenanceSpan(new_spans, ProvenanceSpan{ old_begin, clear_begin - old_begin, span.type, span.root });
        }

        if (clear_end < old_end)
        {
            ProvenanceRootKey right_root = span.root;
            right_root.payload_offset += (clear_end - old_begin);
            AppendProvenanceSpan(new_spans, ProvenanceSpan{ clear_end, old_end - clear_end, span.type, right_root });
        }
    }

    info.spans = std::move(new_spans);
}

void ClearProvenanceInfoForByteRanges(ProvenanceInfo& info, std::span<const ByteRange> byte_ranges)
{
    if (info.spans.empty() || byte_ranges.empty())
    {
        return;
    }

    std::vector<ProvenanceSpan> old_spans = std::move(info.spans);
    std::vector<ProvenanceSpan> preserved_spans;
    preserved_spans.reserve(old_spans.size());

    size_t clear_index = 0;
    for (const ProvenanceSpan& old_span : old_spans)
    {
        const uint64_t old_begin = old_span.offset;
        const uint64_t old_end   = old_begin + old_span.size;
        while (clear_index < byte_ranges.size() &&
               byte_ranges[clear_index].offset + byte_ranges[clear_index].size <= old_begin)
        {
            ++clear_index;
        }

        uint64_t keep_begin = old_begin;
        size_t   scan_index = clear_index;
        while (scan_index < byte_ranges.size())
        {
            const ByteRange& clear       = byte_ranges[scan_index];
            const uint64_t   clear_begin = clear.offset;
            const uint64_t   clear_end   = clear_begin + clear.size;
            if (clear_begin >= old_end)
            {
                break;
            }

            if (keep_begin < clear_begin)
            {
                const uint64_t keep_end  = std::min(clear_begin, old_end);
                auto           kept_root = old_span.root;
                kept_root.payload_offset += keep_begin - old_begin;
                AppendProvenanceSpan(preserved_spans, { keep_begin, keep_end - keep_begin, old_span.type, kept_root });
            }

            if (clear_end >= old_end)
            {
                keep_begin = old_end;
                break;
            }

            keep_begin = std::max(keep_begin, clear_end);
            ++scan_index;
        }

        clear_index = scan_index;
        if (keep_begin < old_end)
        {
            auto kept_root = old_span.root;
            kept_root.payload_offset += keep_begin - old_begin;
            AppendProvenanceSpan(preserved_spans, { keep_begin, old_end - keep_begin, old_span.type, kept_root });
        }
    }

    info.spans = std::move(preserved_spans);
}

void FlattenProvenanceInfoForRootWrites(ProvenanceInfo&                         info,
                                        std::span<const ByteRange>              destination_ranges,
                                        std::span<const RootWriteToBufferRange> root_writes)
{
    if (root_writes.empty())
    {
        ClearProvenanceInfoForByteRanges(info, destination_ranges);
        return;
    }

    if (destination_ranges.size() == 1 && root_writes.size() == 1)
    {
        const ByteRange&              destination = destination_ranges.front();
        const RootWriteToBufferRange& write       = root_writes.front();
        if (write.size > 0 && destination.offset == write.offset && destination.size == write.size)
        {
            FlattenProvenanceInfoForSpan(info, { write.offset, write.size, write.type, write.root });
            return;
        }
    }

    std::vector<ProvenanceSpan> inserted_spans;
    inserted_spans.reserve(root_writes.size());
    for (const RootWriteToBufferRange& write : root_writes)
    {
        if (write.size > 0)
        {
            inserted_spans.push_back({ write.offset, write.size, write.type, write.root });
        }
    }
    std::sort(inserted_spans.begin(), inserted_spans.end(), [](const ProvenanceSpan& lhs, const ProvenanceSpan& rhs) {
        return lhs.offset < rhs.offset;
    });

    std::vector<ProvenanceSpan> old_spans = std::move(info.spans);
    std::vector<ProvenanceSpan> new_spans;
    new_spans.reserve(old_spans.size() + inserted_spans.size());

    size_t clear_index    = 0;
    size_t inserted_index = 0;

    // Merge each preserved old fragment directly into the final result, inserting any preceding root writes first.
    const auto append_preserved_span = [&](const ProvenanceSpan& span) {
        while (inserted_index < inserted_spans.size() && inserted_spans[inserted_index].offset < span.offset)
        {
            AppendProvenanceSpan(new_spans, inserted_spans[inserted_index++]);
        }
        AppendProvenanceSpan(new_spans, span);
    };

    for (const ProvenanceSpan& old_span : old_spans)
    {
        const uint64_t old_begin = old_span.offset;
        const uint64_t old_end   = old_begin + old_span.size;
        while (clear_index < destination_ranges.size() &&
               destination_ranges[clear_index].offset + destination_ranges[clear_index].size <= old_begin)
        {
            ++clear_index;
        }

        uint64_t keep_begin = old_begin;
        size_t   scan_index = clear_index;
        while (scan_index < destination_ranges.size())
        {
            const ByteRange& clear       = destination_ranges[scan_index];
            const uint64_t   clear_begin = clear.offset;
            const uint64_t   clear_end   = clear_begin + clear.size;
            if (clear_begin >= old_end)
            {
                break;
            }

            if (keep_begin < clear_begin)
            {
                const uint64_t keep_end = std::min(clear_begin, old_end);
                auto           root     = old_span.root;
                root.payload_offset += keep_begin - old_begin;
                append_preserved_span({ keep_begin, keep_end - keep_begin, old_span.type, root });
            }

            if (clear_end >= old_end)
            {
                keep_begin = old_end;
                break;
            }

            keep_begin = std::max(keep_begin, clear_end);
            ++scan_index;
        }

        clear_index = scan_index;
        if (keep_begin < old_end)
        {
            auto root = old_span.root;
            root.payload_offset += keep_begin - old_begin;
            append_preserved_span({ keep_begin, old_end - keep_begin, old_span.type, root });
        }
    }

    while (inserted_index < inserted_spans.size())
    {
        AppendProvenanceSpan(new_spans, inserted_spans[inserted_index++]);
    }

    info.spans = std::move(new_spans);
}

void ProvenanceTracker::Reset()
{
    buffer_provenance_entries_.clear();
    push_constant_provenance_entries_.clear();
}

void ProvenanceTracker::ClearBufferProvenanceRange(format::HandleId buffer, uint64_t offset, uint64_t size)
{
    const auto info_iter = buffer_provenance_entries_.find(buffer);
    if (info_iter == buffer_provenance_entries_.end())
    {
        return;
    }

    ClearProvenanceInfoRange(info_iter->second, offset, size);
}

void ProvenanceTracker::ClearBufferProvenanceForByteRanges(format::HandleId           buffer,
                                                           std::span<const ByteRange> byte_ranges)
{
    const auto info_iter = buffer_provenance_entries_.find(buffer);
    if (info_iter == buffer_provenance_entries_.end())
    {
        return;
    }

    ClearProvenanceInfoForByteRanges(info_iter->second, byte_ranges);
}

void ProvenanceTracker::ClearPushConstantProvenance(format::HandleId command_buffer)
{
    push_constant_provenance_entries_[command_buffer].spans.clear();
}

void ProvenanceTracker::ErasePushConstantProvenance(format::HandleId command_buffer)
{
    push_constant_provenance_entries_.erase(command_buffer);
}

void ProvenanceTracker::FlattenBufferProvenanceForRootWrite(const RootWriteToBufferRange& write)
{
    FlattenProvenanceInfoForSpan(buffer_provenance_entries_[write.buffer],
                                 ProvenanceSpan{ write.offset, write.size, write.type, write.root });
}

void ProvenanceTracker::FlattenBufferProvenanceForRootWrites(format::HandleId                        destination_buffer,
                                                             std::span<const ByteRange>              destination_ranges,
                                                             std::span<const RootWriteToBufferRange> root_writes)
{
    auto destination_info_iter = buffer_provenance_entries_.find(destination_buffer);
    if (destination_info_iter == buffer_provenance_entries_.end())
    {
        if (root_writes.empty())
        {
            return;
        }
        ProvenanceInfo info;
        FlattenProvenanceInfoForRootWrites(info, destination_ranges, root_writes);
        buffer_provenance_entries_.emplace(destination_buffer, std::move(info));
        return;
    }

    FlattenProvenanceInfoForRootWrites(destination_info_iter->second, destination_ranges, root_writes);
}

void ProvenanceTracker::FlattenPushConstantProvenanceForWrite(format::HandleId         command_buffer,
                                                              uint32_t                 push_constant_offset,
                                                              uint32_t                 size,
                                                              const ProvenanceRootKey& root)
{
    FlattenProvenanceInfoForSpan(push_constant_provenance_entries_[command_buffer],
                                 ProvenanceSpan{ push_constant_offset, size, ProvenanceRootType::PushConstants, root });
}

std::vector<RootWriteToBufferRange> ProvenanceTracker::BuildRootWritesFromBufferRange(format::HandleId src_buffer,
                                                                                      VkDeviceSize     src_offset,
                                                                                      format::HandleId dst_buffer,
                                                                                      VkDeviceSize     dst_offset,
                                                                                      VkDeviceSize     size) const
{
    std::vector<RootWriteToBufferRange> writes;
    if (size == 0)
    {
        return writes;
    }

    const auto src_info_iter = buffer_provenance_entries_.find(src_buffer);
    if (src_info_iter == buffer_provenance_entries_.end())
    {
        return writes;
    }

    const uint64_t src_begin = src_offset;
    const uint64_t src_end   = src_begin + size;

    for (const auto& span : src_info_iter->second.spans)
    {
        const uint64_t old_begin = span.offset;
        const uint64_t old_end   = old_begin + span.size;

        if (old_end <= src_begin)
        {
            continue;
        }
        if (old_begin >= src_end)
        {
            break;
        }

        const uint64_t overlap_begin = std::max(src_begin, old_begin);
        const uint64_t overlap_end   = std::min(src_end, old_end);
        if (overlap_begin >= overlap_end)
        {
            continue;
        }

        ProvenanceRootKey rebased_root = span.root;
        rebased_root.payload_offset += (overlap_begin - old_begin);

        writes.push_back(RootWriteToBufferRange{ dst_buffer,
                                                 dst_offset + (overlap_begin - src_begin),
                                                 overlap_end - overlap_begin,
                                                 span.type,
                                                 rebased_root });
    }
    return writes;
}

std::vector<RootWriteToBufferRange>
ProvenanceTracker::BuildRootWritesFromBufferElementSpan(const StridedBufferElementSpan& source,
                                                        const StridedBufferElementSpan& destination) const
{
    std::vector<RootWriteToBufferRange> writes;

    const auto source_info_iter = buffer_provenance_entries_.find(source.buffer);
    if (source_info_iter == buffer_provenance_entries_.end() || source_info_iter->second.spans.empty())
    {
        return writes;
    }

    const auto& source_spans = source_info_iter->second.spans;
    size_t      span_index   = 0;
    for (uint64_t address_index = 0; address_index < source.count; ++address_index)
    {
        // Visit source slots in ascending buffer-offset order so source_spans can be swept once. A negative source
        // stride reverses address order relative to ordinal order; using the recovered ordinal preserves the original
        // source-to-destination element mapping.
        const uint64_t     ordinal      = source.byte_stride < 0 ? source.count - 1 - address_index : address_index;
        const VkDeviceSize source_begin = GetSpanElementOffset(source, ordinal);
        const VkDeviceSize source_end   = source_begin + source.element_size;
        const VkDeviceSize destination_begin = GetSpanElementOffset(destination, ordinal);

        // Discard source provenance spans that end before this slot. Because source slots are visited in address
        // order, this cursor never moves backward.
        while (span_index < source_spans.size() &&
               source_spans[span_index].offset + source_spans[span_index].size <= source_begin)
        {
            ++span_index;
        }

        for (size_t current_span = span_index; current_span < source_spans.size(); ++current_span)
        {
            const ProvenanceSpan& span = source_spans[current_span];
            if (span.offset >= source_end)
            {
                break;
            }

            const uint64_t overlap_begin = std::max(source_begin, span.offset);
            const uint64_t overlap_end   = std::min(source_end, span.offset + span.size);
            if (overlap_begin >= overlap_end)
            {
                continue;
            }

            ProvenanceRootKey root = span.root;
            root.payload_offset += overlap_begin - span.offset;

            // Preserve the overlap's byte offset within the element while translating it to the destination slot.
            writes.push_back({ destination.buffer,
                               destination_begin + overlap_begin - source_begin,
                               overlap_end - overlap_begin,
                               span.type,
                               root });
        }
    }
    return writes;
}

bool ProvenanceTracker::ResolveBufferRangeToRoot(format::HandleId                      buffer,
                                                 uint64_t                              offset,
                                                 uint64_t                              query_size,
                                                 ResolvedRootRange&                    out,
                                                 UnresolvedDeviceAddressUseSiteReason& reason) const
{
    GFXRECON_ASSERT(query_size > 0);

    const auto info_iter = buffer_provenance_entries_.find(buffer);
    if (info_iter == buffer_provenance_entries_.end())
    {
        reason = UnresolvedDeviceAddressUseSiteReason::MissingBufferProvenance;
        return false;
    }

    reason = UnresolvedDeviceAddressUseSiteReason::UncoveredRange;
    return ResolveProvenanceRangeToRoot(info_iter->second, offset, query_size, out, reason);
}

bool ProvenanceTracker::ResolvePushConstantRangeToRoot(format::HandleId                      command_buffer,
                                                       uint64_t                              offset_in_push_constants,
                                                       uint64_t                              query_size,
                                                       ResolvedRootRange&                    out,
                                                       UnresolvedDeviceAddressUseSiteReason& reason) const
{
    GFXRECON_ASSERT(query_size > 0);

    const auto info_iter = push_constant_provenance_entries_.find(command_buffer);
    if (info_iter == push_constant_provenance_entries_.end() || info_iter->second.spans.empty())
    {
        reason = UnresolvedDeviceAddressUseSiteReason::MissingPushConstantProvenance;
        return false;
    }

    reason = UnresolvedDeviceAddressUseSiteReason::UncoveredRange;
    return ResolveProvenanceRangeToRoot(info_iter->second, offset_in_push_constants, query_size, out, reason);
}

GFXRECON_END_NAMESPACE(decode)
GFXRECON_END_NAMESPACE(gfxrecon)