#include <algorithm>
#include <thread>
#include <future>
#include <unordered_set>
#include <stacktrace>
#include <wrl/client.h>
#include <dxgi1_6.h>

#include <spdlog/spdlog.h>
#include <utility/Thread.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>
#include <utility/RTTI.hpp>
#include <utility/Scan.hpp>
#include <utility/ScopeGuard.hpp>
#include <utility/DarwinHost.hpp>
#include <sdk/Renderer.hpp>

#include "REFramework.hpp"

#include "WindowFilter.hpp"

#include "D3D12Hook.hpp"

static D3D12Hook* g_d3d12_hook = nullptr;
thread_local bool g_inside_d3d12_hook = false;

D3D12Hook::~D3D12Hook() {
    unhook();
    std::scoped_lock lock{ m_flush_mutex };
    if (m_flush_event != nullptr) {
        CloseHandle(m_flush_event);
        m_flush_event = nullptr;
    }
    m_flush_fence.Reset();
    m_flush_fence_device = nullptr;
}

void D3D12Hook::pace_command_queue(uint32_t max_frames_in_flight, uint32_t timeout_ms) {
    std::scoped_lock lock{ m_flush_mutex };

    if (m_command_queue == nullptr || m_device == nullptr) {
        return;
    }

    if (m_fallback_command_queue != nullptr && m_command_queue == m_fallback_command_queue.Get()) {
        return;
    }

    if (m_flush_fence != nullptr && m_flush_fence_device != (ID3D12Device*)m_device) {
        if (m_flush_event != nullptr) {
            CloseHandle(m_flush_event);
            m_flush_event = nullptr;
        }
        m_flush_fence.Reset();
        m_flush_fence_device = nullptr;
        m_flush_fence_val = 0;
    }

    if (m_flush_fence == nullptr) {
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_flush_fence)))) {
            return;
        }
        m_flush_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        m_flush_fence_device = (ID3D12Device*)m_device;
        m_flush_fence_val = 0;
    }

    if (m_flush_event == nullptr) {
        return;
    }

    const auto fence_val = ++m_flush_fence_val;
    if (SUCCEEDED(m_command_queue->Signal(m_flush_fence.Get(), fence_val))) {
        if (fence_val > max_frames_in_flight) {
            const auto target_val = fence_val - max_frames_in_flight;
            if (m_flush_fence->GetCompletedValue() < target_val) {
                ResetEvent(m_flush_event);
                m_flush_fence->SetEventOnCompletion(target_val, m_flush_event);
                WaitForSingleObject(m_flush_event, timeout_ms);
            }
        }
    }
}

void D3D12Hook::flush_command_queue(uint32_t timeout_ms) {
    pace_command_queue(0, timeout_ms);
}

namespace {
uint64_t s_vram_local_cap = 0;
uint64_t s_vram_shared_cap = 0;

using AdapterGetDescFn = HRESULT(WINAPI*)(IDXGIAdapter*, DXGI_ADAPTER_DESC*);
using AdapterGetDesc1Fn = HRESULT(WINAPI*)(IDXGIAdapter1*, DXGI_ADAPTER_DESC1*);
using AdapterGetDesc2Fn = HRESULT(WINAPI*)(IDXGIAdapter2*, DXGI_ADAPTER_DESC2*);
using AdapterQueryVideoMemoryInfoFn = HRESULT(WINAPI*)(IDXGIAdapter3*, UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO*);
using AdapterGetDesc3Fn = HRESULT(WINAPI*)(IDXGIAdapter4*, DXGI_ADAPTER_DESC3*);

AdapterGetDescFn s_orig_adapter_get_desc = nullptr;
AdapterGetDesc1Fn s_orig_adapter_get_desc1 = nullptr;
AdapterGetDesc2Fn s_orig_adapter_get_desc2 = nullptr;
AdapterQueryVideoMemoryInfoFn s_orig_adapter_query_video_memory_info = nullptr;
AdapterGetDesc3Fn s_orig_adapter_get_desc3 = nullptr;

std::unique_ptr<PointerHook> s_adapter_get_desc_hook{};
std::unique_ptr<PointerHook> s_adapter_get_desc1_hook{};
std::unique_ptr<PointerHook> s_adapter_get_desc2_hook{};
std::unique_ptr<PointerHook> s_adapter_query_video_memory_info_hook{};
std::unique_ptr<PointerHook> s_adapter_get_desc3_hook{};

template <typename DescT>
void clamp_adapter_desc(const char* api_name, DescT* desc) {
    if (desc == nullptr) {
        return;
    }

    const uint64_t orig_vram = desc->DedicatedVideoMemory;
    const uint64_t orig_shared = desc->SharedSystemMemory;
    const uint64_t cap_vram = (s_vram_local_cap > 0) ? (std::min<uint64_t>)(orig_vram, s_vram_local_cap) : orig_vram;
    const uint64_t cap_shared = (s_vram_shared_cap > 0) ? (std::min<uint64_t>)(orig_shared, s_vram_shared_cap) : orig_shared;

    desc->DedicatedVideoMemory = static_cast<SIZE_T>(cap_vram);
    desc->SharedSystemMemory = static_cast<SIZE_T>(cap_shared);

    static std::once_flag s_log_desc_once;
    std::call_once(s_log_desc_once, [&]() {
        spdlog::info(
            "DarwinHost: Clamped DXGI {} VRAM {} MiB -> {} MiB, Shared {} MiB -> {} MiB",
            api_name,
            orig_vram / (1024ULL * 1024ULL),
            cap_vram / (1024ULL * 1024ULL),
            orig_shared / (1024ULL * 1024ULL),
            cap_shared / (1024ULL * 1024ULL));
    });
}

HRESULT WINAPI hooked_adapter_get_desc(IDXGIAdapter* adapter, DXGI_ADAPTER_DESC* desc) {
    const auto hr = s_orig_adapter_get_desc(adapter, desc);
    if (SUCCEEDED(hr)) {
        clamp_adapter_desc("GetDesc", desc);
    }
    return hr;
}

HRESULT WINAPI hooked_adapter_get_desc1(IDXGIAdapter1* adapter, DXGI_ADAPTER_DESC1* desc) {
    const auto hr = s_orig_adapter_get_desc1(adapter, desc);
    if (SUCCEEDED(hr)) {
        clamp_adapter_desc("GetDesc1", desc);
    }
    return hr;
}

HRESULT WINAPI hooked_adapter_get_desc2(IDXGIAdapter2* adapter, DXGI_ADAPTER_DESC2* desc) {
    const auto hr = s_orig_adapter_get_desc2(adapter, desc);
    if (SUCCEEDED(hr)) {
        clamp_adapter_desc("GetDesc2", desc);
    }
    return hr;
}

HRESULT WINAPI hooked_adapter_query_video_memory_info(
    IDXGIAdapter3* adapter,
    UINT node_index,
    DXGI_MEMORY_SEGMENT_GROUP segment_group,
    DXGI_QUERY_VIDEO_MEMORY_INFO* info)
{
    const auto hr = s_orig_adapter_query_video_memory_info(adapter, node_index, segment_group, info);
    if (SUCCEEDED(hr) && info != nullptr) {
        const uint64_t orig_budget = info->Budget;
        const uint64_t cap = (segment_group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) ? s_vram_local_cap : s_vram_shared_cap;
        if (cap > 0) {
            info->Budget = (std::min<UINT64>)(info->Budget, cap);
            info->AvailableForReservation = (std::min<UINT64>)(info->AvailableForReservation, info->Budget / 2ULL);
        }

        if (segment_group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
            static std::once_flag s_log_budget_once;
            std::call_once(s_log_budget_once, [&]() {
                spdlog::info(
                    "DarwinHost: Clamped DXGI QueryVideoMemoryInfo LOCAL Budget {} MiB -> {} MiB (Usage {} MiB)",
                    orig_budget / (1024ULL * 1024ULL),
                    info->Budget / (1024ULL * 1024ULL),
                    info->CurrentUsage / (1024ULL * 1024ULL));
            });
        }
    }
    return hr;
}

HRESULT WINAPI hooked_adapter_get_desc3(IDXGIAdapter4* adapter, DXGI_ADAPTER_DESC3* desc) {
    const auto hr = s_orig_adapter_get_desc3(adapter, desc);
    if (SUCCEEDED(hr)) {
        clamp_adapter_desc("GetDesc3", desc);
    }
    return hr;
}

template <typename FnT>
bool install_adapter_slot_hook(
    void** vtable,
    size_t slot,
    FnT& orig_out,
    std::unique_ptr<PointerHook>& hook_out,
    FnT detour_fn,
    const char* name)
{
    if (vtable == nullptr || IsBadReadPtr(&vtable[slot], sizeof(void*)) ||
        vtable[slot] == nullptr || IsBadReadPtr(vtable[slot], sizeof(void*))) {
        return false;
    }

    try {
        orig_out = reinterpret_cast<FnT>(vtable[slot]);
        hook_out = std::make_unique<PointerHook>(&vtable[slot], reinterpret_cast<void*>(detour_fn));
        return true;
    } catch (const std::exception& e) {
        spdlog::warn("DarwinHost: Failed to hook IDXGIAdapter slot {} ({}): {}", slot, name, e.what());
        orig_out = nullptr;
        hook_out.reset();
        return false;
    }
}
} // namespace

void D3D12Hook::install_dxgi_vram_budget_hooks() {
    if (!utility::DarwinHost::is_darwin()) {
        return;
    }

    static std::once_flag s_dxgi_vram_hook_once;
    std::call_once(s_dxgi_vram_hook_once, []() {
        uint64_t local_cap = 0;
        uint64_t shared_cap = 0;
        if (!utility::DarwinHost::get_vram_budget_caps(local_cap, shared_cap)) {
            return;
        }

        auto dxgi_module = GetModuleHandleA("dxgi.dll");
        if (dxgi_module == nullptr) {
            dxgi_module = LoadLibraryA("dxgi.dll");
        }
        if (dxgi_module == nullptr) {
            return;
        }

        auto create_dxgi_factory1 = reinterpret_cast<decltype(CreateDXGIFactory1)*>(GetProcAddress(dxgi_module, "CreateDXGIFactory1"));
        if (create_dxgi_factory1 == nullptr) {
            return;
        }

        Microsoft::WRL::ComPtr<IDXGIFactory1> factory1{};
        if (FAILED(create_dxgi_factory1(IID_PPV_ARGS(&factory1))) || factory1 == nullptr) {
            return;
        }

        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1{};
        if (FAILED(factory1->EnumAdapters1(0, &adapter1)) || adapter1 == nullptr) {
            return;
        }

        Microsoft::WRL::ComPtr<IDXGIAdapter4> adapter4{};
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3{};
        void** vtable = nullptr;
        size_t max_slots = 12;

        if (SUCCEEDED(adapter1.As(&adapter4)) && adapter4 != nullptr) {
            vtable = *(void***)adapter4.Get();
            max_slots = 19;
        } else if (SUCCEEDED(adapter1.As(&adapter3)) && adapter3 != nullptr) {
            vtable = *(void***)adapter3.Get();
            max_slots = 18;
        } else {
            vtable = *(void***)adapter1.Get();
            max_slots = 11;
        }

        if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * max_slots)) {
            spdlog::warn("DarwinHost: Invalid IDXGIAdapter vtable for VRAM budget hooks");
            return;
        }

        s_vram_local_cap = local_cap;
        s_vram_shared_cap = shared_cap;

        uint32_t hooked_count = 0;
        if (install_adapter_slot_hook(vtable, 8, s_orig_adapter_get_desc, s_adapter_get_desc_hook, &hooked_adapter_get_desc, "GetDesc")) {
            ++hooked_count;
        }
        if (install_adapter_slot_hook(vtable, 10, s_orig_adapter_get_desc1, s_adapter_get_desc1_hook, &hooked_adapter_get_desc1, "GetDesc1")) {
            ++hooked_count;
        }
        if (max_slots > 11 && install_adapter_slot_hook(vtable, 11, s_orig_adapter_get_desc2, s_adapter_get_desc2_hook, &hooked_adapter_get_desc2, "GetDesc2")) {
            ++hooked_count;
        }
        if (max_slots > 14 && install_adapter_slot_hook(vtable, 14, s_orig_adapter_query_video_memory_info, s_adapter_query_video_memory_info_hook, &hooked_adapter_query_video_memory_info, "QueryVideoMemoryInfo")) {
            ++hooked_count;
        }
        if (max_slots > 18 && install_adapter_slot_hook(vtable, 18, s_orig_adapter_get_desc3, s_adapter_get_desc3_hook, &hooked_adapter_get_desc3, "GetDesc3")) {
            ++hooked_count;
        }

        spdlog::info(
            "DarwinHost: Installed DXGI VRAM budget caps ({} hooks; Local <= {} MiB, Shared <= {} MiB)",
            hooked_count,
            local_cap / (1024ULL * 1024ULL),
            shared_cap / (1024ULL * 1024ULL));
    });
}

static bool is_direct_command_queue_seh(ID3D12CommandQueue* queue) {
    if (queue == nullptr || !utility::DarwinHost::is_valid_command_queue(queue)) {
        return false;
    }
    bool is_direct = false;
    __try {
        const auto desc = queue->GetDesc();
        is_direct = (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        is_direct = false;
    }
    return is_direct;
}

static IDXGISwapChain3* try_query_swapchain_seh(void* candidate) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return nullptr;
    }

    const auto ptr_val = (uintptr_t)candidate;
    if (utility::DarwinHost::is_darwin() && utility::DarwinHost::is_host_darwin_pointer(ptr_val)) {
        return nullptr;
    }

    void** vtable = *(void***)candidate;
    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * 10)) {
        return nullptr;
    }

    const auto vtable_val = (uintptr_t)vtable;
    if (utility::DarwinHost::is_darwin() && utility::DarwinHost::is_host_darwin_pointer(vtable_val)) {
        return nullptr;
    }

    const auto fn = (uintptr_t)vtable[0];
    if (utility::DarwinHost::is_darwin() && utility::DarwinHost::is_host_darwin_pointer(fn)) {
        return nullptr;
    }

    IDXGISwapChain3* sc = nullptr;
    __try {
        IUnknown* unk = (IUnknown*)candidate;
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&sc))) && sc != nullptr) {
            return sc;
        }
        IDXGISwapChain* base_sc = nullptr;
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&base_sc))) && base_sc != nullptr) {
            if (SUCCEEDED(base_sc->QueryInterface(IID_PPV_ARGS(&sc))) && sc != nullptr) {
                base_sc->Release();
                return sc;
            }
            base_sc->Release();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }

    return nullptr;
}

static IDXGISwapChain3* scan_for_swapchain_seh(void* base_obj, size_t max_scan = 0x800) {
    if (base_obj == nullptr || IsBadReadPtr(base_obj, sizeof(void*))) {
        return nullptr;
    }

    for (size_t offset = 0; offset <= max_scan - sizeof(void*); offset += sizeof(void*)) {
        const auto candidate_addr = (uintptr_t)base_obj + offset;
        if (IsBadReadPtr((void*)candidate_addr, sizeof(void*))) {
            break;
        }

        void* candidate = *(void**)candidate_addr;
        auto sc = try_query_swapchain_seh(candidate);
        if (sc != nullptr) {
            return sc;
        }
    }

    return nullptr;
}

static IDXGISwapChain3* get_engine_swapchain() {
    try {
        // 1. Output layer present_state & output_layer
        auto output_layer = sdk::renderer::get_output_layer();
        if (output_layer != nullptr && !IsBadReadPtr(output_layer, sizeof(void*))) {
            auto present_state = output_layer->get_present_state();
            if (present_state != nullptr) {
                auto sc = scan_for_swapchain_seh(present_state, 0x800);
                if (sc != nullptr) {
                    spdlog::info("D3D12Hook: Found real engine swapchain in present_state: {:x}", (uintptr_t)sc);
                    return sc;
                }
            }

            auto sc = scan_for_swapchain_seh(output_layer, 0x800);
            if (sc != nullptr) {
                spdlog::info("D3D12Hook: Found real engine swapchain in output_layer: {:x}", (uintptr_t)sc);
                return sc;
            }
        }

        // 2. Renderer singleton
        auto renderer = sdk::renderer::get_renderer();
        if (renderer != nullptr && !IsBadReadPtr(renderer, sizeof(void*))) {
            auto sc = scan_for_swapchain_seh(renderer, 0x4000);
            if (sc != nullptr) {
                spdlog::info("D3D12Hook: Found real engine swapchain in renderer: {:x}", (uintptr_t)sc);
                return sc;
            }
        }

        // 3. Root layer
        auto root = sdk::renderer::get_root_layer();
        if (root != nullptr && !IsBadReadPtr(root, sizeof(void*))) {
            auto sc = scan_for_swapchain_seh(root, 0x800);
            if (sc != nullptr) {
                spdlog::info("D3D12Hook: Found real engine swapchain in root_layer: {:x}", (uintptr_t)sc);
                return sc;
            }
        }
    } catch (...) {
        spdlog::warn("D3D12Hook: Exception while searching for engine swapchain");
    }

    return nullptr;
}

void* D3D12Hook::Streamline::link_swapchain_to_cmd_queue(void* rcx, void* rdx, void* r8, void* r9) {
    if (g_inside_d3d12_hook) {
        spdlog::info("[Streamline] linkSwapchainToCmdQueue: {:x} (inside D3D12 hook)", (uintptr_t)_ReturnAddress());

        auto& hook = D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook;
        return hook->get_original<decltype(link_swapchain_to_cmd_queue)>()(rcx, rdx, r8, r9);
    }

    if (g_framework == nullptr) {
        auto& hook = D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook;
        return hook->get_original<decltype(link_swapchain_to_cmd_queue)>()(rcx, rdx, r8, r9);
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    spdlog::info("[Streamline] linkSwapchainToCmdQueue: {:x}", (uintptr_t)_ReturnAddress());

    bool hook_was_nullptr = g_d3d12_hook == nullptr;

    if (g_d3d12_hook != nullptr) {
        g_framework->on_reset(); // Needed to prevent a crash due to resources hanging around
        g_d3d12_hook->unhook(); // Removes all vtable hooks
    }

    auto& hook = D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook;
    const auto result = hook->get_original<decltype(link_swapchain_to_cmd_queue)>()(rcx, rdx, r8, r9);

    if (s_captured_command_queue_raw.load(std::memory_order_acquire) == nullptr) {
        for (void* arg : {rcx, rdx, r8, r9}) {
            if (arg != nullptr && is_direct_command_queue_seh((ID3D12CommandQueue*)arg)) {
                auto q = (ID3D12CommandQueue*)arg;
                std::scoped_lock lock{ s_capture_mutex };
                if (s_captured_command_queue == nullptr) {
                    s_captured_command_queue = q;
                    s_captured_command_queue_raw.store(q, std::memory_order_release);
                    spdlog::info("[Streamline] Captured direct game command queue from linkSwapchainToCmdQueue: {:x}", (uintptr_t)q);
                }
                break;
            }
        }
    }

    // Re-hooks present after the above function creates the swapchain
    // This allows the hook to immediately still function
    // rather than waiting on the hook monitor to notice the hook isn't working
    if (!hook_was_nullptr) {
        g_framework->hook_d3d12();
    }

    return result;
}

HRESULT WINAPI D3D12Hook::create_swapchain(IDXGIFactory4* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* p_fullscreen_desc, IDXGIOutput* p_restrict_to_output, IDXGISwapChain** swap_chain) {
    auto create_swap_chain_fn = s_create_swapchain_hook->get_original<decltype(D3D12Hook::create_swapchain)*>();

    if (g_inside_d3d12_hook) {
        spdlog::info("create_swapchain (inside D3D12 hook)");
        return create_swap_chain_fn(factory, device, hwnd, desc, p_fullscreen_desc, p_restrict_to_output, swap_chain);
    }

    spdlog::info("create_swapchain called");

    if (device != nullptr) {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))) && queue != nullptr) {
            std::scoped_lock lock{ s_capture_mutex };
            s_captured_command_queue = queue;
            s_captured_command_queue_raw.store(queue.Get(), std::memory_order_release);
            if (utility::DarwinHost::is_darwin() && s_original_execute_command_lists != nullptr) {
                s_execute_command_lists_hook.reset();
            }
            spdlog::info("D3D12Hook: Captured real game command queue from create_swapchain: {:x}", (uintptr_t)queue.Get());
        }
    }

    if (g_framework == nullptr) {
        return create_swap_chain_fn(factory, device, hwnd, desc, p_fullscreen_desc, p_restrict_to_output, swap_chain);
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    bool hook_was_nullptr = g_d3d12_hook == nullptr;

    if (g_d3d12_hook != nullptr && g_framework->get_d3d12_hook() != nullptr) {
        g_framework->on_reset(); // Needed to prevent a crash due to resources hanging around
        g_d3d12_hook->unhook(); // Removes all vtable hooks
    }

    const auto result = create_swap_chain_fn(factory, device, hwnd, desc, p_fullscreen_desc, p_restrict_to_output, swap_chain);

    if (result == S_OK && g_d3d12_hook != nullptr && desc != nullptr && desc->BufferCount > 0) {
        g_d3d12_hook->m_swapchain_buffer_count = desc->BufferCount;
    }

    // Dynamic recovery on Darwin/Wine if offset scan wasn't resolved during dummy device creation
    if (result == S_OK && s_command_queue_offset == 0 && utility::DarwinHost::is_darwin() && swap_chain != nullptr && *swap_chain != nullptr) {
        spdlog::info("D3D12Hook: Dynamically initializing offsets from real swapchain on Darwin");
        s_factory_vtable = *(void***)factory;
        s_swapchain_vtable = *(void***)*swap_chain;

        s_command_queue_offset = utility::DarwinHost::find_command_queue_offset(*swap_chain, device);
        if (s_command_queue_offset != 0) {
            s_wine_cq_delta = utility::DarwinHost::calculate_command_queue_delta(*swap_chain, s_command_queue_offset, device);
            if (g_d3d12_hook != nullptr) {
                g_d3d12_hook->hook_impl();
            }
        }
    }

    // rather than waiting on the hook monitor to notice the hook isn't working
    if (!hook_was_nullptr) {
        g_framework->hook_d3d12();
    }

    return result;
}

void WINAPI D3D12Hook::execute_command_lists(ID3D12CommandQueue* queue, UINT num_command_lists, ID3D12CommandList* const* command_lists) {
    auto orig_exec = s_original_execute_command_lists;

    if (s_captured_command_queue_raw.load(std::memory_order_acquire) == nullptr && is_direct_command_queue_seh(queue)) {
        std::scoped_lock lock{ s_capture_mutex };
        if (s_captured_command_queue == nullptr) {
            s_captured_command_queue = queue;
            s_captured_command_queue_raw.store(queue, std::memory_order_release);
            spdlog::info("D3D12Hook: Captured direct game command queue via ExecuteCommandLists: {:x}", (uintptr_t)queue);
        }
        if (utility::DarwinHost::is_darwin() && orig_exec != nullptr) {
            s_execute_command_lists_hook.reset();
        }
    }

    if (orig_exec != nullptr) {
        orig_exec(queue, num_command_lists, command_lists);
        return;
    }

    auto hook = s_execute_command_lists_hook.get();
    if (hook == nullptr) {
        queue->ExecuteCommandLists(num_command_lists, command_lists);
        return;
    }

    auto orig = hook->get_original<decltype(D3D12Hook::execute_command_lists)*>();
    if (orig != nullptr) {
        orig(queue, num_command_lists, command_lists);
    } else {
        queue->ExecuteCommandLists(num_command_lists, command_lists);
    }
}

void D3D12Hook::hook_streamline(HMODULE dlssg_module) try {
    if (D3D12Hook::s_streamline.setup) {
        return;
    }

    std::scoped_lock _{D3D12Hook::s_streamline.hook_mutex};

    if (D3D12Hook::s_streamline.setup) {
        return;
    }

    spdlog::info("[Streamline] Hooking Streamline");

    if (dlssg_module == nullptr) {
        dlssg_module = GetModuleHandleW(L"sl.dlss_g.dll");
    }

    if (dlssg_module == nullptr) {
        spdlog::error("[Streamline] Failed to get sl.dlss_g.dll module handle");
        return;
    }

    const auto str = utility::scan_string(dlssg_module, "linkSwapchainToCmdQueue");

    if (!str) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue");
        return;
    }

    const auto str_ref = utility::scan_displacement_reference(dlssg_module, *str);

    if (!str_ref) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue reference");
        return;
    }

    const auto fn = utility::find_function_start_with_call(*str_ref);

    if (!fn) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue function");
        return;
    }

    D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook = std::make_unique<FunctionHook>(*fn, (uintptr_t)&Streamline::link_swapchain_to_cmd_queue);

    if (D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook->create()) {
        spdlog::info("[Streamline] Hooked linkSwapchainToCmdQueue");
    } else {
        spdlog::error("[Streamline] Failed to hook linkSwapchainToCmdQueue");
    }

    D3D12Hook::s_streamline.setup = true;
} catch(...) {
    spdlog::error("[Streamline] Failed to hook Streamline");
}

bool D3D12Hook::hook() {
    spdlog::info("Hooking D3D12");

    g_d3d12_hook = this;
    g_inside_d3d12_hook = true;

    utility::ScopeGuard guard{[]() {
        g_inside_d3d12_hook = false;
    }};

    if (s_command_queue_offset != 0 && s_swapchain_vtable != nullptr && s_factory_vtable != nullptr) {
        spdlog::info("Reinitializing D3D12Hook via known pointers");

        try {
            hook_impl();
        } catch (const std::exception& e) {
            spdlog::error("Failed to initialize hooks: {}", e.what());
            m_hooked = false;
        }

        return m_hooked;
    }

    IDXGISwapChain1* swap_chain1{ nullptr };
    IDXGISwapChain3* swap_chain{ nullptr };
    ID3D12Device* device{ nullptr };

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    DXGI_SWAP_CHAIN_DESC1 swap_chain_desc1;

    ZeroMemory(&swap_chain_desc1, sizeof(swap_chain_desc1));

    swap_chain_desc1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swap_chain_desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_chain_desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    swap_chain_desc1.BufferCount = 2;
    swap_chain_desc1.SampleDesc.Count = 1;
    swap_chain_desc1.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    swap_chain_desc1.Width = 1;
    swap_chain_desc1.Height = 1;

    // Manually get D3D12CreateDevice export because the user may be running Windows 7
    const auto d3d12_module = LoadLibraryA("d3d12.dll");
    if (d3d12_module == nullptr) {
        spdlog::error("Failed to load d3d12.dll");
        return false;
    }

    auto d3d12_create_device = (decltype(D3D12CreateDevice)*)GetProcAddress(d3d12_module, "D3D12CreateDevice");
    if (d3d12_create_device == nullptr) {
        spdlog::error("Failed to get D3D12CreateDevice export");
        return false;
    }

    spdlog::info("Creating dummy device");

    if (utility::DarwinHost::is_darwin()) {
        utility::DarwinHost::enforce_metal3_mode();
        spdlog::info("macOS / D3DMetal environment detected, creating dummy device with enumerated adapter");
        if (FAILED(utility::DarwinHost::create_d3d12_dummy_device(d3d12_create_device, feature_level, &device))) {
            spdlog::error("Failed to create D3D12 dummy device under D3DMetal");
            return false;
        }

        utility::DarwinHost::verify_metal3_mode();
    } else {
        // Get the original on-disk bytes of the D3D12CreateDevice export
        const auto original_bytes = utility::get_original_bytes(d3d12_create_device);

        // Temporarily unhook D3D12CreateDevice
        // it allows compatibility with ReShade and other overlays that hook it
        // this is just a dummy device anyways, we don't want the other overlays to be able to use it
        if (original_bytes) {
            spdlog::info("D3D12CreateDevice appears to be hooked, temporarily unhooking");

            std::vector<uint8_t> hooked_bytes(original_bytes->size());
            memcpy(hooked_bytes.data(), d3d12_create_device, original_bytes->size());

            ProtectionOverride protection_override{ d3d12_create_device, original_bytes->size(), PAGE_EXECUTE_READWRITE };
            memcpy(d3d12_create_device, original_bytes->data(), original_bytes->size());
            
            if (FAILED(d3d12_create_device(nullptr, feature_level, IID_PPV_ARGS(&device)))) {
                spdlog::error("Failed to create D3D12 Dummy device");
                memcpy(d3d12_create_device, hooked_bytes.data(), hooked_bytes.size());
                return false;
            }

            spdlog::info("Restoring hooked bytes for D3D12CreateDevice");
            memcpy(d3d12_create_device, hooked_bytes.data(), hooked_bytes.size());
        } else { // D3D12CreateDevice is not hooked
            if (FAILED(d3d12_create_device(nullptr, feature_level, IID_PPV_ARGS(&device)))) {
                spdlog::error("Failed to create D3D12 Dummy device");
                return false;
            }
        }
    }

    spdlog::info("Dummy device: {:x}", (uintptr_t)device);

    // Manually get CreateDXGIFactory export because the user may be running Windows 7
    const auto dxgi_module = LoadLibraryA("dxgi.dll");
    if (dxgi_module == nullptr) {
        spdlog::error("Failed to load dxgi.dll");
        return false;
    }

    D3D12Hook::install_dxgi_vram_budget_hooks();

    auto create_dxgi_factory2 = (decltype(CreateDXGIFactory2)*)GetProcAddress(dxgi_module, "CreateDXGIFactory2");
    auto create_dxgi_factory1 = (decltype(CreateDXGIFactory1)*)GetProcAddress(dxgi_module, "CreateDXGIFactory1");
    auto create_dxgi_factory = (decltype(CreateDXGIFactory)*)GetProcAddress(dxgi_module, "CreateDXGIFactory");

    if (create_dxgi_factory == nullptr && create_dxgi_factory1 == nullptr && create_dxgi_factory2 == nullptr) {
        spdlog::error("Failed to get CreateDXGIFactory export");
        return false;
    }

    spdlog::info("Creating dummy DXGI factory");

    IDXGIFactory4* factory{ nullptr };
    HRESULT factory_hr = E_FAIL;
    if (create_dxgi_factory2 != nullptr) {
        factory_hr = create_dxgi_factory2(0, IID_PPV_ARGS(&factory));
    }
    if (FAILED(factory_hr) && create_dxgi_factory1 != nullptr) {
        factory_hr = create_dxgi_factory1(IID_PPV_ARGS(&factory));
    }
    if (FAILED(factory_hr) && create_dxgi_factory != nullptr) {
        factory_hr = create_dxgi_factory(IID_PPV_ARGS(&factory));
    }
    if (FAILED(factory_hr) || factory == nullptr) {
        spdlog::error("Failed to create D3D12 Dummy DXGI Factory");
        return false;
    }

    s_factory_vtable = *(void***)factory;

    // Hook CreateSwapChainForHwnd immediately on factory if not already hooked
    if (s_create_swapchain_hook == nullptr && s_factory_vtable != nullptr) {
        try {
            if (!IsBadReadPtr(&s_factory_vtable[15], sizeof(void*)) && 
                s_factory_vtable[15] != nullptr && 
                !IsBadReadPtr(s_factory_vtable[15], sizeof(void*))) 
            {
                auto& create_swapchain_fn = s_factory_vtable[15]; // CreateSwapChainForHwnd
                s_create_swapchain_hook = std::make_unique<PointerHook>(&create_swapchain_fn, &D3D12Hook::create_swapchain);
                spdlog::info("D3D12Hook: Hooked CreateSwapChainForHwnd early");
            }
        } catch (const std::exception& e) {
            spdlog::warn("D3D12Hook: Failed to hook CreateSwapChainForHwnd early: {}", e.what());
        }
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_desc.Priority = 0;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queue_desc.NodeMask = 0;

    spdlog::info("Creating dummy command queue");

    ID3D12CommandQueue* command_queue{ nullptr };
    if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&command_queue)))) {
        spdlog::error("Failed to create D3D12 Dummy Command Queue");
        return false;
    }

    s_command_queue_vtable = *(void***)command_queue;

    HWND hwnd = 0;
    WNDCLASSEX wc{};
    bool any_succeed = false;

    // Check if the game engine already has a real swapchain (crucial on Darwin where creating
    // an offscreen dummy window can cause an AB-BA deadlock with Wine's Cocoa window manager).
    IDXGISwapChain3* engine_swapchain = get_engine_swapchain();
    if (engine_swapchain != nullptr) {
        swap_chain = engine_swapchain;
        if (SUCCEEDED(swap_chain->QueryInterface(IID_PPV_ARGS(&swap_chain1)))) {
            spdlog::info("D3D12Hook: Captured real engine swapchain directly, bypassing dummy window creation");
            any_succeed = true;
        } else {
            swap_chain->Release();
            swap_chain = nullptr;
        }
    }

    if (!any_succeed) {
        spdlog::info("Creating dummy swapchain");

        auto init_dummy_window = [&]() {
            // fallback to CreateSwapChainForHwnd
            wc.cbSize = sizeof(WNDCLASSEX);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = DefWindowProc;
            wc.cbClsExtra = 0;
            wc.cbWndExtra = 0;
            wc.hInstance = GetModuleHandle(NULL);
            wc.hIcon = NULL;
            wc.hCursor = NULL;
            wc.hbrBackground = NULL;
            wc.lpszMenuName = NULL;
            wc.lpszClassName = TEXT("REFRAMEWORK_DX12_DUMMY");
            wc.hIconSm = NULL;

            ::RegisterClassEx(&wc);

            DWORD style = WS_OVERLAPPEDWINDOW;
            if (utility::DarwinHost::is_darwin()) {
                // WS_OVERLAPPEDWINDOW forces Wine's Mac driver to allocate a full Cocoa NSWindow
                // on a background thread, causing an AB-BA deadlock with the game's GUI thread.
                // Using WS_POPUP | WS_DISABLED creates a lightweight, headless window.
                style = WS_POPUP | WS_DISABLED;
            }

            hwnd = ::CreateWindow(wc.lpszClassName, TEXT("REF DX Dummy Window"), style, 0, 0, 100, 100, NULL, NULL, wc.hInstance, NULL);

            if (hwnd != nullptr) {
                // Drain any pending creation messages from Wine's queue
                MSG msg{};
                while (PeekMessage(&msg, hwnd, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessage(&msg);
                }
            }

            swap_chain_desc1.BufferCount = 3;
            swap_chain_desc1.Width = 0;
            swap_chain_desc1.Height = 0;
            swap_chain_desc1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            swap_chain_desc1.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            swap_chain_desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            swap_chain_desc1.SampleDesc.Count = 1;
            swap_chain_desc1.SampleDesc.Quality = 0;
            swap_chain_desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            swap_chain_desc1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            swap_chain_desc1.Scaling = DXGI_SCALING_STRETCH;
            swap_chain_desc1.Stereo = FALSE;
        };

        std::vector<std::function<bool ()>> swapchain_attempts;

        // Attempt: Composition (cleanest on Windows, no HWND; skip on Darwin where it is unsupported)
        if (!utility::DarwinHost::is_darwin()) {
            swapchain_attempts.push_back([&]() {
                return !FAILED(factory->CreateSwapChainForComposition(command_queue, &swap_chain_desc1, nullptr, &swap_chain1));
            });
        }

        // Attempt: Lightweight offscreen dummy window
        // Note: We NEVER pass the real game window to dummy swapchain creation on any platform,
        // as attaching and releasing a dummy swapchain destroys the window's Metal/DXGI surface.
        swapchain_attempts.push_back([&]() {
            init_dummy_window();
            if (hwnd == nullptr) return false;

            return !FAILED(factory->CreateSwapChainForHwnd(command_queue, hwnd, &swap_chain_desc1, nullptr, nullptr, &swap_chain1));
        });

        // Attempt: Desktop Window - ONLY on native Windows!
        // CRITICAL: On Darwin / CrossOver / D3DMetal, GetDesktopWindow() has NO CAMetalLayer.
        // Passing it to CreateSwapChainForHwnd triggers an uncatchable _abort() in D3DMetal (exit 9).
        if (!utility::DarwinHost::is_darwin()) {
            swapchain_attempts.push_back([&]() {
                return !FAILED(factory->CreateSwapChainForHwnd(command_queue, GetDesktopWindow(), &swap_chain_desc1, nullptr, nullptr, &swap_chain1));
            });
        }

        for (auto i = 0; i < swapchain_attempts.size(); i++) {
            auto& attempt = swapchain_attempts[i];
            
            try {
                spdlog::info("Trying swapchain attempt {}", i);

                if (attempt()) {
                    spdlog::info("Created dummy swapchain on attempt {}", i);
                    any_succeed = true;
                    break;
                }
            } catch (std::exception& e) {
                spdlog::error("Failed to create dummy swapchain on attempt {}: {}", i, e.what());
            } catch(...) {
                spdlog::error("Failed to create dummy swapchain on attempt {}: unknown exception", i);
            }

            spdlog::error("Attempt {} failed", i);
        }

        if (!any_succeed) {
            spdlog::error("Failed to create D3D12 Dummy Swap Chain");

            if (hwnd) {
                ::DestroyWindow(hwnd);
                MSG msg{};
                while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessage(&msg);
                }
            }

            if (wc.lpszClassName != nullptr) {
                ::UnregisterClass(wc.lpszClassName, wc.hInstance);
            }

            if (command_queue != nullptr) {
                command_queue->Release();
                command_queue = nullptr;
            }
            if (device != nullptr) {
                device->Release();
                device = nullptr;
            }
            if (factory != nullptr) {
                factory->Release();
                factory = nullptr;
            }

            // On Darwin, do not panic if dummy swapchain creation fails.
            // s_create_swapchain_hook is already armed on the factory and will hook the real
            // swapchain dynamically as soon as the game engine calls CreateSwapChainForHwnd.
            if (utility::DarwinHost::is_darwin() && s_create_swapchain_hook != nullptr) {
                spdlog::info("DarwinHost: Early dummy swapchain creation skipped; standing by for real swapchain intercept");
                m_hooked = true;
                return true;
            }

            return false;
        }

        spdlog::info("Querying dummy swapchain");

        if (FAILED(swap_chain1->QueryInterface(IID_PPV_ARGS(&swap_chain)))) {
            spdlog::error("Failed to retrieve D3D12 DXGI SwapChain");
            return false;
        }
    }

    try {
        const auto ti = utility::rtti::get_type_info(swap_chain1);
        const auto swapchain_classname = ti != nullptr && ti->name() != nullptr ? std::string_view{ti->name()} : "unknown";
        const auto raw_name = ti != nullptr && ti->raw_name() != nullptr ? std::string_view{ti->raw_name()} : "unknown";

        spdlog::info("Swapchain type info: {}", swapchain_classname);
        spdlog::info("Swapchain raw type info: {}", raw_name);
        
        if (swapchain_classname.contains("interposer::DXGISwapChain")) { // DLSS3
            spdlog::info("Found Streamline (DLSSFG) swapchain during dummy initialization: {:x}", (uintptr_t)swap_chain1);
            m_using_frame_generation_swapchain = true;
        } else if (swapchain_classname.contains("FrameInterpolationSwapChain")) { // FSR3
            spdlog::info("Found FSR3 swapchain during dummy initialization: {:x}", (uintptr_t)swap_chain1);
            m_using_frame_generation_swapchain = true;
        } else if (GetModuleHandleA("sl.interposer.dll") != nullptr) {
            spdlog::info("Found Streamline module (sl.interposer.dll) during dummy initialization: {:x}", (uintptr_t)swap_chain1);
            m_using_frame_generation_swapchain = true;
        }
    } catch (const std::exception& e) {
        spdlog::error("Failed to get type info: {}", e.what());
    } catch (...) {
        spdlog::error("Failed to get type info: unknown exception");
    }


    spdlog::info("Finding command queue offset");

    s_command_queue_offset = 0;
    s_wine_cq_delta = 0;

    if (utility::DarwinHost::is_darwin()) {
        s_command_queue_offset = utility::DarwinHost::find_command_queue_offset(swap_chain1, command_queue);
    } else {
        // Find the command queue offset in the swapchain
        for (auto i = 0; i < 512 * sizeof(void*); i += sizeof(void*)) {
            const auto base = (uintptr_t)swap_chain1 + i;

            // reached the end
            if (IsBadReadPtr((void*)base, sizeof(void*))) {
                break;
            }

            auto data = *(ID3D12CommandQueue**)base;

            if (data == command_queue) {
                s_command_queue_offset = i;
                spdlog::info("Found command queue offset: {:x}", i);
                break;
            }
        }
    }

    auto target_swapchain = swap_chain;

    // Scan throughout the swapchain for a valid pointer to scan through
    // this is usually only necessary for Proton
    if (s_command_queue_offset == 0) {
        bool should_break = false;

        for (auto base = 0; base < 512 * sizeof(void*); base += sizeof(void*)) {
            const auto pre_scan_base = (uintptr_t)swap_chain1 + base;

            // reached the end
            if (IsBadReadPtr((void*)pre_scan_base, sizeof(void*))) {
                break;
            }

            const auto scan_base = *(uintptr_t*)pre_scan_base;

            if (scan_base == 0 || IsBadReadPtr((void*)scan_base, sizeof(void*))) {
                continue;
            }

            for (auto i = 0; i < 512 * sizeof(void*); i += sizeof(void*)) {
                const auto pre_data = scan_base + i;

                if (IsBadReadPtr((void*)pre_data, sizeof(void*))) {
                    break;
                }

                auto data = *(ID3D12CommandQueue**)pre_data;

                const auto matches_queue = (data == command_queue);

                if (matches_queue) {
                    // If we hook Streamline's Swapchain, the menu fails to render correctly/flickers
                    // So we switch out the swapchain with the internal one owned by Streamline
                    // Side note: Even though we are scanning for Proton here,
                    // this doubles as an offset scanner for the real swapchain inside Streamline (or FSR3)
                    if (m_using_frame_generation_swapchain) {
                        target_swapchain = (IDXGISwapChain3*)scan_base;
                    }

                    if (!m_using_frame_generation_swapchain) {
                        m_using_proton_swapchain = true;
                    }

                    s_command_queue_offset = i;
                    s_proton_swapchain_offset = base;
                    should_break = true;

                    spdlog::info("Proton potentially detected");
                    spdlog::info("Found command queue offset: {:x}", i);
                    break;
                }
            }

            if (m_using_proton_swapchain || should_break) {
                break;
            }
        }
    }

    if (s_command_queue_offset == 0) {
        spdlog::error("Failed to find command queue offset");
        return false;
    }

    if (utility::DarwinHost::is_darwin() && s_command_queue_offset != 0) {
        const auto scan_object = m_using_proton_swapchain ? *(uintptr_t*)((uintptr_t)swap_chain1 + s_proton_swapchain_offset) : (uintptr_t)swap_chain1;
        s_wine_cq_delta = utility::DarwinHost::calculate_command_queue_delta((void*)scan_object, s_command_queue_offset, command_queue);
    }

    s_swapchain_vtable = *(void***)target_swapchain;
    s_factory_vtable = *(void***)factory;

    // Release dummy objects and destroy dummy window BEFORE installing hooks!
    // This guarantees Wine/winemac.drv Cocoa window destruction completes cleanly
    // without deadlocking against intercepted rendering calls on the game's threads.
    if (command_queue != nullptr) {
        command_queue->Release();
        command_queue = nullptr;
    }
    if (swap_chain1 != nullptr) {
        swap_chain1->Release();
        swap_chain1 = nullptr;
    }
    if (swap_chain != nullptr) {
        swap_chain->Release();
        swap_chain = nullptr;
    }
    if (device != nullptr) {
        device->Release();
        device = nullptr;
    }
    if (factory != nullptr) {
        factory->Release();
        factory = nullptr;
    }

    if (hwnd) {
        ::DestroyWindow(hwnd);
        MSG msg{};
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    if (wc.lpszClassName != nullptr) {
        ::UnregisterClass(wc.lpszClassName, wc.hInstance);
    }

    try {
        hook_impl();
    } catch (const std::exception& e) {
        spdlog::error("Failed to initialize hooks: {}", e.what());
        m_hooked = false;
    }

    return m_hooked;
}

void D3D12Hook::hook_impl() {
    spdlog::info("Initializing hooks");

    hook_streamline();

    m_present_hook.reset();
    m_swapchain_hook.reset();

    m_is_phase_1 = true;

    auto& present_fn = s_swapchain_vtable[8]; // Present
    m_present_hook = std::make_unique<PointerHook>(&present_fn, &D3D12Hook::present);

    if (s_execute_command_lists_hook == nullptr && s_command_queue_vtable != nullptr) {
        if (!utility::DarwinHost::is_darwin() || s_captured_command_queue_raw.load(std::memory_order_acquire) == nullptr) {
            try {
                if (!IsBadReadPtr(&s_command_queue_vtable[10], sizeof(void*)) && s_command_queue_vtable[10] != nullptr) {
                    auto& exec_fn = s_command_queue_vtable[10];
                    s_original_execute_command_lists = reinterpret_cast<decltype(D3D12Hook::execute_command_lists)*>(exec_fn);
                    s_execute_command_lists_hook = std::make_unique<PointerHook>(&exec_fn, &D3D12Hook::execute_command_lists);
                    spdlog::info("D3D12Hook: Hooked ID3D12CommandQueue::ExecuteCommandLists");
                }
            } catch (const std::exception& e) {
                spdlog::warn("D3D12Hook: Failed to hook ExecuteCommandLists: {}", e.what());
            }
        }
    }

    if (s_create_swapchain_hook == nullptr && s_factory_vtable != nullptr) {
        try {
            if (!IsBadReadPtr(&s_factory_vtable[15], sizeof(void*)) && 
                s_factory_vtable[15] != nullptr && 
                !IsBadReadPtr(s_factory_vtable[15], sizeof(void*))) 
            {
                auto& create_swapchain_fn = s_factory_vtable[15]; // CreateSwapChainForHwnd
                s_create_swapchain_hook = std::make_unique<PointerHook>(&create_swapchain_fn, &D3D12Hook::create_swapchain);
            } else {
                spdlog::warn("D3D12Hook: s_factory_vtable[15] is not readable, skipping CreateSwapChainForHwnd hook");
            }
        } catch (const std::exception& e) {
            spdlog::warn("D3D12Hook: Failed to hook CreateSwapChainForHwnd: {}", e.what());
        }
    }

    m_hooked = true;
}

bool D3D12Hook::unhook() {
    std::unique_lock<std::recursive_mutex> lock{};
    if (g_framework != nullptr) {
        lock = std::unique_lock<std::recursive_mutex>{g_framework->get_hook_monitor_mutex()};
    }

    if (!m_hooked) {
        return true;
    }

    spdlog::info("Unhooking D3D12");

    m_command_queue = nullptr;
    m_fallback_command_queue.Reset();
    // Do NOT reset s_captured_command_queue or s_execute_command_lists_hook:
    // The game's command queue remains valid across swapchain resets.

    m_present_hook.reset();
    m_swapchain_hook.reset();

    m_hooked = false;
    m_is_phase_1 = true;

    return true;
}

thread_local int32_t g_present_depth = 0;

HRESULT WINAPI D3D12Hook::present(IDXGISwapChain3* swap_chain, uint64_t sync_interval, uint64_t flags, void* r9) {
    if (g_framework == nullptr || g_d3d12_hook == nullptr) {
        if (g_d3d12_hook != nullptr) {
            if (g_d3d12_hook->m_is_phase_1 && g_d3d12_hook->m_present_hook != nullptr) {
                auto orig = g_d3d12_hook->m_present_hook->get_original<decltype(D3D12Hook::present)*>();
                if (orig != nullptr) {
                    return orig(swap_chain, sync_interval, flags, r9);
                }
            } else if (!g_d3d12_hook->m_is_phase_1 && g_d3d12_hook->m_swapchain_hook != nullptr) {
                auto orig = g_d3d12_hook->m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
                if (orig != nullptr) {
                    return orig(swap_chain, sync_interval, flags, r9);
                }
            }
        }
        if (s_swapchain_vtable != nullptr && s_swapchain_vtable[8] != nullptr) {
            auto orig = (decltype(D3D12Hook::present)*)s_swapchain_vtable[8];
            if ((uintptr_t)orig != (uintptr_t)&D3D12Hook::present) {
                return orig(swap_chain, sync_interval, flags, r9);
            }
        }
        return S_OK;
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    auto d3d12 = g_d3d12_hook;

    decltype(D3D12Hook::present)* present_fn{nullptr};

    if (d3d12->m_is_phase_1) {
        present_fn = d3d12->m_present_hook->get_original<decltype(D3D12Hook::present)*>();
    } else {
        present_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
    }

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    if (d3d12->m_is_phase_1 && WindowFilter::get().is_filtered(swapchain_wnd)) {
        //present_fn = d3d12->m_present_hook->get_original<decltype(D3D12Hook::present)*>();
        return present_fn(swap_chain, sync_interval, flags, r9);
    }

    if (!d3d12->m_is_phase_1 && swap_chain != d3d12->m_swapchain_hook->get_instance()) {
        return present_fn(swap_chain, sync_interval, flags, r9);
    }

    if (d3d12->m_is_phase_1) {
        // Remove the present hook, we will just rely on the vtable hook below
        // because we don't want to cause any conflicts with other hooks
        // vtable hooks are the least intrusive
        // And doing a global pointer replacement seems to have
        // conflicts with Streamline's hooks, causing unexplainable crashes
        d3d12->m_present_hook.reset();

        // vtable hook the swapchain instead of global hooking
        // this seems safer for whatever reason
        // if we globally hook the vtable pointers, it causes all sorts of weird conflicts with other hooks
        // dont hook present though via this hook so other hooks dont get confused
        d3d12->m_swapchain_hook = std::make_unique<VtableHook>(swap_chain);
        //d3d12->m_swapchain_hook->hook_method(2, (uintptr_t)&D3D12Hook::release);
        d3d12->m_swapchain_hook->hook_method(8, (uintptr_t)&D3D12Hook::present);
        d3d12->m_swapchain_hook->hook_method(13, (uintptr_t)&D3D12Hook::resize_buffers);
        d3d12->m_swapchain_hook->hook_method(14, (uintptr_t)&D3D12Hook::resize_target);
        d3d12->m_is_phase_1 = false;

        present_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
    }

    const bool is_test = (flags & DXGI_PRESENT_TEST) != 0;
    d3d12->m_inside_present = !is_test;

    if (d3d12->m_swapchain_buffer_count == 0 || d3d12->m_swap_chain != swap_chain) {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(swap_chain->GetDesc(&desc)) && desc.BufferCount > 0) {
            d3d12->m_swapchain_buffer_count = desc.BufferCount;
        } else if (d3d12->m_swapchain_buffer_count == 0) {
            d3d12->m_swapchain_buffer_count = 3;
        }
    }

    d3d12->m_swap_chain = swap_chain;

    if (d3d12->m_device == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device4> temp_device{};
        swap_chain->GetDevice(IID_PPV_ARGS(&temp_device));
        d3d12->m_device = temp_device.Get();
    }

    // Prefer real game command queue captured from ExecuteCommandLists or create_swapchain
    if (auto* captured = s_captured_command_queue_raw.load(std::memory_order_acquire); captured != nullptr) {
        d3d12->m_command_queue = captured;
    } else if (d3d12->s_command_queue_offset >= sizeof(void*) && (d3d12->s_command_queue_offset % sizeof(void*) == 0)) {
        if (d3d12->m_using_proton_swapchain) {
            const auto real_swapchain = *(uintptr_t*)((uintptr_t)swap_chain + d3d12->s_proton_swapchain_offset);
            if (real_swapchain != 0 && !IsBadReadPtr((void*)(real_swapchain + d3d12->s_command_queue_offset), sizeof(void*))) {
                d3d12->m_command_queue = *(ID3D12CommandQueue**)(real_swapchain + d3d12->s_command_queue_offset);
            }
        } else {
            const auto cq_addr = (uintptr_t)swap_chain + d3d12->s_command_queue_offset;
            if (!IsBadReadPtr((void*)cq_addr, sizeof(void*))) {
                d3d12->m_command_queue = *(ID3D12CommandQueue**)cq_addr;
            }
        }

        if (s_wine_cq_delta != 0 && d3d12->m_command_queue != nullptr) {
            d3d12->m_command_queue = (ID3D12CommandQueue*)((uintptr_t)d3d12->m_command_queue + s_wine_cq_delta);
        }
    } else {
        d3d12->m_command_queue = nullptr;
    }

    // Dynamic scan of swapchain if command queue not resolved yet (skip on Darwin where swapchain holds native host objects)
    if (!utility::DarwinHost::is_darwin() && !utility::DarwinHost::is_valid_command_queue(d3d12->m_command_queue)) {
        d3d12->m_command_queue = nullptr;
        for (size_t off = sizeof(void*); off < 512 * sizeof(void*); off += sizeof(void*)) {
            const auto addr = (uintptr_t)swap_chain + off;
            if (IsBadReadPtr((void*)addr, sizeof(void*))) break;
            auto candidate = *(ID3D12CommandQueue**)addr;
            if (candidate != nullptr && is_direct_command_queue_seh(candidate)) {
                spdlog::info("D3D12Hook: Dynamically resolved direct command queue in swapchain at offset 0x{:X}: {:x}", off, (uintptr_t)candidate);
                d3d12->m_command_queue = candidate;
                {
                    std::scoped_lock lock{ s_capture_mutex };
                    s_captured_command_queue = candidate;
                    s_captured_command_queue_raw.store(candidate, std::memory_order_release);
                }
                d3d12->s_command_queue_offset = off;
                break;
            }
        }
    }

    // Validate that m_command_queue is a genuine, callable Win32 COM interface.
    // If not (e.g. on macOS / D3DMetal where swapchain stores raw Metal pointers),
    // create a dedicated command queue directly on the real ID3D12Device.
    static ID3D12CommandQueue* s_last_validated_queue{nullptr};
    static bool s_last_validation_result{false};

    bool is_cq_valid = false;
    if (d3d12->m_command_queue != nullptr && d3d12->m_command_queue == s_last_validated_queue) {
        is_cq_valid = s_last_validation_result;
    } else {
        is_cq_valid = utility::DarwinHost::is_valid_command_queue(d3d12->m_command_queue);
        s_last_validated_queue = d3d12->m_command_queue;
        s_last_validation_result = is_cq_valid;
    }

    if (!is_cq_valid) {
        if (d3d12->m_command_queue != nullptr) {
            spdlog::warn("D3D12Hook: Resolved pointer {:x} is not a valid COM command queue, using fallback", (uintptr_t)d3d12->m_command_queue);
            d3d12->m_command_queue = nullptr;
        }

        if (d3d12->m_fallback_command_queue == nullptr && d3d12->m_device != nullptr) {
            D3D12_COMMAND_QUEUE_DESC queue_desc{};
            queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
            queue_desc.NodeMask = 0;

            const auto hr = d3d12->m_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&d3d12->m_fallback_command_queue));
            if (SUCCEEDED(hr) && d3d12->m_fallback_command_queue != nullptr) {
                spdlog::info("D3D12Hook: Successfully created dedicated fallback command queue: {:x}", (uintptr_t)d3d12->m_fallback_command_queue.Get());
            } else {
                spdlog::error("D3D12Hook: Failed to create dedicated fallback command queue: 0x{:X}", (uint32_t)hr);
            }
        }

        if (d3d12->m_fallback_command_queue != nullptr) {
            d3d12->m_command_queue = d3d12->m_fallback_command_queue.Get();
            s_last_validated_queue = d3d12->m_command_queue;
            s_last_validation_result = true;
        }
    }

    if (d3d12->m_swapchain_0 == nullptr) {
        d3d12->m_swapchain_0 = swap_chain;
        spdlog::info("D3D12Hook: Primary swapchain registered: {:x}", (uintptr_t)swap_chain);
    } else if (d3d12->m_swapchain_1 == nullptr && swap_chain != d3d12->m_swapchain_0) {
        d3d12->m_swapchain_1 = swap_chain;
        spdlog::info("D3D12Hook: Secondary swapchain registered: {:x}", (uintptr_t)swap_chain);
    }
    
    // Restore the original bytes
    // if an infinite loop occurs, this will prevent the game from crashing
    // while keeping our hook intact
    if (g_present_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{present_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{present_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(present_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Present fixed");
        }

        if ((uintptr_t)present_fn != (uintptr_t)D3D12Hook::present && g_present_depth == 1) {
            spdlog::info("Attempting to call real present function");

            ++g_present_depth;
            const auto result = present_fn(swap_chain, sync_interval, flags, r9);
            --g_present_depth;

            if (result != S_OK && result != DXGI_STATUS_OCCLUDED) {
                spdlog::error("Present failed: {:x}", result);
            }

            return result;
        }

        spdlog::info("Just returning S_OK");
        return S_OK;
    }

    if (!is_test && d3d12->m_on_present) {
        d3d12->m_on_present(*d3d12);
    }

    ++g_present_depth;

    auto result = S_OK;
    
    if (utility::DarwinHost::is_darwin() || !d3d12->m_ignore_next_present) {
        result = present_fn(swap_chain, sync_interval, flags, r9);

        if (result != S_OK && result != DXGI_STATUS_OCCLUDED) {
            spdlog::error("Present failed: {:x}", result);
        }
        d3d12->m_ignore_next_present = false;
    } else {
        d3d12->m_ignore_next_present = false;
    }

    --g_present_depth;

    if (!is_test && result == S_OK && d3d12->m_on_post_present) {
        d3d12->m_on_post_present(*d3d12);
    }

    d3d12->m_inside_present = false;

    if (utility::DarwinHost::is_darwin() && !is_test && SUCCEEDED(result) && g_framework != nullptr && !g_framework->is_app_active()) {
        d3d12->pace_command_queue(1);
    }

    return result;
}

thread_local int32_t g_resize_buffers_depth = 0;

HRESULT WINAPI D3D12Hook::resize_buffers(IDXGISwapChain3* swap_chain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT new_format, UINT swap_chain_flags) {
    if (g_framework == nullptr || g_d3d12_hook == nullptr) {
        if (g_d3d12_hook != nullptr && g_d3d12_hook->m_swapchain_hook != nullptr) {
            auto orig = g_d3d12_hook->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_buffers)*>(13);
            if (orig != nullptr) {
                return orig(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
            }
        }
        if (s_swapchain_vtable != nullptr && s_swapchain_vtable[13] != nullptr) {
            auto orig = (decltype(D3D12Hook::resize_buffers)*)s_swapchain_vtable[13];
            if ((uintptr_t)orig != (uintptr_t)&D3D12Hook::resize_buffers) {
                return orig(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
            }
        }
        return S_OK;
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    spdlog::info("D3D12 resize buffers called");
    spdlog::info(" Parameters: buffer_count {} width {} height {} new_format {} swap_chain_flags {}", buffer_count, width, height, new_format, swap_chain_flags);

    // Walk the callstack and print out module names
    try {
        std::string callstack_str{};
        for (const auto& entry : std::stacktrace::current()) {
            //spdlog::info(" {}", entry.description());
            callstack_str += entry.description() + "\n";
        }

        spdlog::info("callstack: \n{}", callstack_str); // because this can be running on a different thread and get garbled in the middle of the log
    } catch (const std::exception& e) {
        spdlog::error("Failed to print callstack: {}", e.what());
    } catch(...) {
        spdlog::error("Failed to print callstack: unknown exception");
    }

    auto d3d12 = g_d3d12_hook;
    //auto& hook = d3d12->m_resize_buffers_hook;
    //auto resize_buffers_fn = hook->get_original<decltype(D3D12Hook::resize_buffers)*>();

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    /*if (WindowFilter::get().is_filtered(swapchain_wnd)) {
        return resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
    }*/

    auto resize_buffers_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_buffers)*>(13);

    d3d12->m_display_width = width;
    d3d12->m_display_height = height;

    if (buffer_count > 0) {
        d3d12->m_swapchain_buffer_count = buffer_count;
    } else {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(swap_chain->GetDesc(&desc)) && desc.BufferCount > 0) {
            d3d12->m_swapchain_buffer_count = desc.BufferCount;
        }
    }

    if (g_resize_buffers_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{resize_buffers_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{resize_buffers_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(resize_buffers_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Resize buffers fixed");
        }

        if ((uintptr_t)resize_buffers_fn != (uintptr_t)&D3D12Hook::resize_buffers && g_resize_buffers_depth == 1) {
            spdlog::info("Attempting to call the real resize buffers function");

            ++g_resize_buffers_depth;
            const auto result = resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
            --g_resize_buffers_depth;

            if (result != S_OK) {
                spdlog::error("Resize buffers failed: {:x}", result);
            }

            return result;
        } else {
            spdlog::info("Just returning S_OK");
            return S_OK;
        }
    }

    if (utility::DarwinHost::is_darwin()) {
        d3d12->flush_command_queue(2000);
    }

    if (d3d12->m_on_resize_buffers) {
        d3d12->m_on_resize_buffers(*d3d12);
    }

    ++g_resize_buffers_depth;

    const auto result = resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
    
    if (result != S_OK) {
        spdlog::error("Resize buffers failed: {:x}", result);
    }

    --g_resize_buffers_depth;

    return result;
}

thread_local int32_t g_resize_target_depth = 0;

HRESULT WINAPI D3D12Hook::resize_target(IDXGISwapChain3* swap_chain, const DXGI_MODE_DESC* new_target_parameters) {
    if (g_framework == nullptr || g_d3d12_hook == nullptr) {
        if (g_d3d12_hook != nullptr && g_d3d12_hook->m_swapchain_hook != nullptr) {
            auto orig = g_d3d12_hook->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_target)*>(14);
            if (orig != nullptr) {
                return orig(swap_chain, new_target_parameters);
            }
        }
        if (s_swapchain_vtable != nullptr && s_swapchain_vtable[14] != nullptr) {
            auto orig = (decltype(D3D12Hook::resize_target)*)s_swapchain_vtable[14];
            if ((uintptr_t)orig != (uintptr_t)&D3D12Hook::resize_target) {
                return orig(swap_chain, new_target_parameters);
            }
        }
        return S_OK;
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    spdlog::info("D3D12 resize target called");
    spdlog::info(" Parameters: new_target_parameters {:x}", (uintptr_t)new_target_parameters);

    // Walk the callstack and print out module names
    try {
        std::string callstack_str{};
        for (const auto& entry : std::stacktrace::current()) {
            //spdlog::info(" {}", entry.description());
            callstack_str += entry.description() + "\n";
        }

        spdlog::info("callstack: \n{}", callstack_str); // because this can be running on a different thread and get garbled in the middle of the log
    } catch (const std::exception& e) {
        spdlog::error("Failed to print callstack: {}", e.what());
    } catch(...) {
        spdlog::error("Failed to print callstack: unknown exception");
    }

    auto d3d12 = g_d3d12_hook;
    //auto resize_target_fn = d3d12->m_resize_target_hook->get_original<decltype(D3D12Hook::resize_target)*>();

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    /*if (WindowFilter::get().is_filtered(swapchain_wnd)) {
        return resize_target_fn(swap_chain, new_target_parameters);
    }*/

    auto resize_target_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_target)*>(14);

    if (new_target_parameters != nullptr) {
        d3d12->m_render_width = new_target_parameters->Width;
        d3d12->m_render_height = new_target_parameters->Height;
    }

    // Restore the original code to the resize_buffers function.
    if (g_resize_target_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{resize_target_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{resize_target_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(resize_target_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Resize target fixed");
        }

        if ((uintptr_t)resize_target_fn != (uintptr_t)&D3D12Hook::resize_target && g_resize_target_depth == 1) {
            spdlog::info("Attempting to call the real resize target function");

            ++g_resize_target_depth;
            const auto result = resize_target_fn(swap_chain, new_target_parameters);
            --g_resize_target_depth;

            if (result != S_OK) {
                spdlog::error("Resize target failed: {:x}", result);
            }

            return result;
        } else {
            spdlog::info("Just returning S_OK");
            return S_OK;
        }
    }

    if (d3d12->m_on_resize_target) {
        d3d12->m_on_resize_target(*d3d12);
    }

    ++g_resize_target_depth;

    const auto result = resize_target_fn(swap_chain, new_target_parameters);
    
    if (result != S_OK) {
        spdlog::error("Resize target failed: {:x}", result);
    }

    --g_resize_target_depth;

    return result;
}
