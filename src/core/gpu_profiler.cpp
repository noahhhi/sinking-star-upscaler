#include "gpu_profiler.h"
#include "logger.h"
#include <algorithm>
#include <cmath>
#include <numeric>

namespace ss {

bool GpuProfiler::Init(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIAdapter3* adapter) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (initialized_ || !device || !queue) return initialized_;

    QueryPerformanceFrequency(&qpc_freq_);
    cpu_frame_ms_.reserve(kMaxCpuSamples);

    device_ = device;
    queue_ = queue;
    adapter_ = adapter;
    if (adapter_) adapter_->AddRef();

    if (FAILED(queue_->GetTimestampFrequency(&gpu_freq_)) || gpu_freq_ == 0) {
        SS_LOG_WARN("GpuProfiler: GetTimestampFrequency failed");
        gpu_freq_ = 1000000000ULL;
    }

    D3D12_QUERY_HEAP_DESC qdesc = {};
    qdesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qdesc.Count = kNumSlots * kMaxTimestampsPerFrame;
    qdesc.NodeMask = 0;
    HRESULT hr = device_->CreateQueryHeap(&qdesc, IID_PPV_ARGS(&query_heap_));
    if (FAILED(hr)) {
        SS_LOG_ERR("GpuProfiler: CreateQueryHeap failed hr=0x%08X", (unsigned)hr);
        return false;
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = static_cast<UINT64>(kNumSlots) * kMaxTimestampsPerFrame * sizeof(uint64_t);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = device_->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_buf_));
    if (FAILED(hr)) {
        SS_LOG_ERR("GpuProfiler: CreateCommittedResource readback failed hr=0x%08X", (unsigned)hr);
        query_heap_->Release();
        query_heap_ = nullptr;
        return false;
    }

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr)) {
        SS_LOG_ERR("GpuProfiler: CreateFence failed hr=0x%08X", (unsigned)hr);
        readback_buf_->Release();
        readback_buf_ = nullptr;
        query_heap_->Release();
        query_heap_ = nullptr;
        return false;
    }

    for (uint32_t i = 0; i < kNumSlots; ++i) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&resolve_alloc_[i])))) {
            SS_LOG_ERR("GpuProfiler: CreateCommandAllocator failed");
            return false;
        }
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, resolve_alloc_[0], nullptr, IID_PPV_ARGS(&resolve_cmd_)))) {
        SS_LOG_ERR("GpuProfiler: CreateCommandList failed");
        return false;
    }
    resolve_cmd_->Close();

    initialized_ = true;
    SS_LOG_INFO("GpuProfiler initialized: gpu_freq=%llu Hz", (unsigned long long)gpu_freq_);
    return true;
}

void GpuProfiler::Shutdown() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (resolve_cmd_) { resolve_cmd_->Release(); resolve_cmd_ = nullptr; }
    for (uint32_t i = 0; i < kNumSlots; ++i) {
        if (resolve_alloc_[i]) { resolve_alloc_[i]->Release(); resolve_alloc_[i] = nullptr; }
    }
    if (fence_) { fence_->Release(); fence_ = nullptr; }
    if (readback_buf_) { readback_buf_->Release(); readback_buf_ = nullptr; }
    if (query_heap_) { query_heap_->Release(); query_heap_ = nullptr; }
    if (adapter_) { adapter_->Release(); adapter_ = nullptr; }
    initialized_ = false;
}

void GpuProfiler::OnPresentEnd() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    std::lock_guard<std::mutex> lock(mtx_);
    if (has_last_qpc_ && qpc_freq_.QuadPart > 0) {
        double dt_ms = 1000.0 * double(now.QuadPart - last_qpc_.QuadPart) / double(qpc_freq_.QuadPart);
        if (dt_ms > 0.05 && dt_ms < 5000.0) {
            if (cpu_frame_ms_.size() < kMaxCpuSamples) {
                cpu_frame_ms_.push_back(dt_ms);
            } else {
                cpu_frame_ms_[cpu_write_idx_ % kMaxCpuSamples] = dt_ms;
            }
            cpu_write_idx_++;
        }
    }
    last_qpc_ = now;
    has_last_qpc_ = true;

    if (initialized_ && queue_ && fence_) {
        ResolveCompletedSlots();
    }
}

void GpuProfiler::ResolveCompletedSlots() {
    if (!fence_ || !readback_buf_) return;
    uint64_t completed = fence_->GetCompletedValue();

    void* mapped = nullptr;
    D3D12_RANGE readRange = {0, static_cast<SIZE_T>(kNumSlots) * kMaxTimestampsPerFrame * sizeof(uint64_t)};
    bool isMapped = false;

    for (uint32_t s = 0; s < kNumSlots; ++s) {
        auto& slot = slots_[s];
        if (!slot.has_data || slot.fence_value == 0 || slot.fence_value > completed) continue;
        if (slot.query_count < 2) {
            slot.has_data = false;
            continue;
        }
        if (!isMapped) {
            if (FAILED(readback_buf_->Map(0, &readRange, &mapped))) return;
            isMapped = true;
        }
        const uint64_t* base = static_cast<const uint64_t*>(mapped) + s * kMaxTimestampsPerFrame;
        double tickToMs = 1000.0 / double(gpu_freq_);

        uint64_t firstTs = base[0];
        uint64_t lastTs = base[slot.query_count - 1];
        double totalMs = (lastTs > firstTs) ? double(lastTs - firstTs) * tickToMs : 0.0;

        if (totalMs > 0.01 && totalMs < 500.0) {
            std::array<double, static_cast<size_t>(PassBucket::COUNT)> frameBuckets = {};
            for (const auto& sp : slot.spans) {
                if (sp.end_idx < slot.query_count && base[sp.end_idx] >= base[sp.start_idx]) {
                    frameBuckets[static_cast<size_t>(sp.bucket)] +=
                        double(base[sp.end_idx] - base[sp.start_idx]) * tickToMs;
                }
            }
            accum_gpu_total_ms_ += totalMs;
            for (size_t i = 0; i < frameBuckets.size(); ++i) {
                accum_pass_ms_[i] += frameBuckets[i];
            }
            gpu_samples_++;
            last_draws_ = slot.draws;
            last_dispatches_ = slot.dispatches;
        }

        slot.has_data = false;
        slot.spans.clear();
        slot.query_count = 0;
    }

    if (isMapped) {
        D3D12_RANGE writtenRange = {0, 0};
        readback_buf_->Unmap(0, &writtenRange);
    }
}

void GpuProfiler::BeginFrame(ID3D12GraphicsCommandList* cmdList) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!initialized_ || !cmdList || !query_heap_) return;

    cur_slot_ = (cur_slot_ + 1) % kNumSlots;
    auto& slot = slots_[cur_slot_];
    // If slot still pending on GPU, skip recording this frame to avoid overwriting active readback
    if (slot.has_data && fence_->GetCompletedValue() < slot.fence_value) {
        frame_open_ = false;
        return;
    }

    slot.spans.clear();
    slot.query_count = 0;
    slot.draws = 0;
    slot.dispatches = 0;
    slot.has_data = false;
    cur_draws_ = 0;
    cur_dispatches_ = 0;

    uint32_t heapBase = cur_slot_ * kMaxTimestampsPerFrame;
    cmdList->EndQuery(query_heap_, D3D12_QUERY_TYPE_TIMESTAMP, heapBase + 0);
    slot.query_count = 1;
    active_bucket_ = PassBucket::Other;
    active_start_query_ = 0;
    frame_open_ = true;
}

void GpuProfiler::SwitchPass(ID3D12GraphicsCommandList* cmdList, PassBucket bucket) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!initialized_ || !frame_open_ || !cmdList || !query_heap_) return;
    if (bucket == active_bucket_) return;

    auto& slot = slots_[cur_slot_];
    if (slot.query_count + 1 >= kMaxTimestampsPerFrame) return;

    uint32_t qIdx = slot.query_count++;
    uint32_t heapBase = cur_slot_ * kMaxTimestampsPerFrame;
    cmdList->EndQuery(query_heap_, D3D12_QUERY_TYPE_TIMESTAMP, heapBase + qIdx);
    slot.spans.push_back({active_bucket_, active_start_query_, qIdx});

    active_bucket_ = bucket;
    active_start_query_ = qIdx;
}

void GpuProfiler::EndFrameOnQueue() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!initialized_ || !frame_open_ || !queue_ || !query_heap_ || !readback_buf_ || !resolve_cmd_) return;

    auto& slot = slots_[cur_slot_];
    uint32_t heapBase = cur_slot_ * kMaxTimestampsPerFrame;

    resolve_alloc_[cur_slot_]->Reset();
    resolve_cmd_->Reset(resolve_alloc_[cur_slot_], nullptr);

    if (slot.query_count < kMaxTimestampsPerFrame) {
        uint32_t qIdx = slot.query_count++;
        resolve_cmd_->EndQuery(query_heap_, D3D12_QUERY_TYPE_TIMESTAMP, heapBase + qIdx);
        slot.spans.push_back({active_bucket_, active_start_query_, qIdx});
    }

    resolve_cmd_->ResolveQueryData(
        query_heap_, D3D12_QUERY_TYPE_TIMESTAMP,
        heapBase, slot.query_count,
        readback_buf_, static_cast<UINT64>(heapBase) * sizeof(uint64_t));

    if (SUCCEEDED(resolve_cmd_->Close())) {
        ID3D12CommandList* lists[] = { resolve_cmd_ };
        queue_->ExecuteCommandLists(1, lists);
    }

    slot.draws = cur_draws_;
    slot.dispatches = cur_dispatches_;
    frame_open_ = false;
    slot.fence_value = ++fence_counter_;
    slot.has_data = true;
    queue_->Signal(fence_, slot.fence_value);
}

void GpuProfiler::ResetStats() {
    std::lock_guard<std::mutex> lock(mtx_);
    cpu_frame_ms_.clear();
    cpu_write_idx_ = 0;
    accum_gpu_total_ms_ = 0.0;
    accum_pass_ms_.fill(0.0);
    gpu_samples_ = 0;
}

FrameStatsSnapshot GpuProfiler::GetFrameStats() const {
    std::lock_guard<std::mutex> lock(mtx_);
    FrameStatsSnapshot out;
    if (adapter_) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
        if (SUCCEEDED(adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
            out.vram_usage_mb = double(vmi.CurrentUsage) / (1024.0 * 1024.0);
            out.vram_budget_mb = double(vmi.Budget) / (1024.0 * 1024.0);
        }
    }
    if (cpu_frame_ms_.empty()) return out;

    std::vector<double> sorted = cpu_frame_ms_;
    std::sort(sorted.begin(), sorted.end());
    size_t n = sorted.size();
    double sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);

    out.samples = n;
    out.avg_ms = sum / double(n);
    out.fps = (out.avg_ms > 0.0) ? (1000.0 / out.avg_ms) : 0.0;
    out.min_ms = sorted.front();
    out.max_ms = sorted.back();
    out.p50_ms = sorted[n / 2];
    out.p95_ms = sorted[std::min(n - 1, (n * 95) / 100)];
    out.p99_ms = sorted[std::min(n - 1, (n * 99) / 100)];

    // Standard 1% Low FPS: 1000 / mean(worst 1% frame times)
    size_t k1 = std::max<size_t>(1, n / 100);
    double sum1 = 0.0;
    for (size_t i = n - k1; i < n; ++i) sum1 += sorted[i];
    out.one_pct_low_fps = 1000.0 / (sum1 / double(k1));

    size_t k01 = std::max<size_t>(1, n / 1000);
    double sum01 = 0.0;
    for (size_t i = n - k01; i < n; ++i) sum01 += sorted[i];
    out.point_one_pct_low_fps = 1000.0 / (sum01 / double(k01));

    return out;
}

GpuProfileSnapshot GpuProfiler::GetGpuProfile() const {
    std::lock_guard<std::mutex> lock(mtx_);
    GpuProfileSnapshot out;
    out.gpu_frames_sampled = gpu_samples_;
    out.draw_calls = last_draws_;
    out.dispatches = last_dispatches_;
    if (gpu_samples_ > 0) {
        double inv = 1.0 / double(gpu_samples_);
        out.gpu_total_ms = accum_gpu_total_ms_ * inv;
        for (size_t i = 0; i < out.pass_ms.size(); ++i) {
            out.pass_ms[i] = accum_pass_ms_[i] * inv;
        }
    }
    return out;
}

} // namespace ss
