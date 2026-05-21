#include "render_hook.h"
#include "imgui/imgui.h"
#include "imgui/imgui_impl_dx12.h"
#include "imgui/imgui_impl_win32.h"
#include "kiero/minhook/include/MinHook.h"

#include <cstdarg>
#include <cstdio>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
    constexpr size_t kPresentIndex = 8;
    constexpr size_t kPresent1Index = 22;
    constexpr size_t kResizeBuffersIndex = 13;
    constexpr size_t kExecuteCommandListsIndex = 10;
    constexpr int kMinPresentCallsBeforeInit = 8;

    using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain* self, UINT syncInterval, UINT flags);
    using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain* self, UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params);
    using ResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain* self, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
    using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue* self, UINT numLists, ID3D12CommandList* const* lists);

    PresentFn oPresent = nullptr;
    Present1Fn oPresent1 = nullptr;
    ResizeBuffersFn oResizeBuffers = nullptr;
    ExecuteCommandListsFn oExecuteCommandLists = nullptr;

    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* commandQueue = nullptr;
    bool ownsCommandQueue = false;
    ID3D12GraphicsCommandList* commandList = nullptr;
    ID3D12DescriptorHeap* heapRtv = nullptr;
    ID3D12DescriptorHeap* heapSrv = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceCounter = 0;

    struct FrameContext
    {
        ID3D12CommandAllocator* Allocator = nullptr;
        ID3D12Resource* RenderTarget = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE Rtv = {};
        UINT64 LastFence = 0;
    };

    FrameContext* frames = nullptr;
    UINT bufferCount = 0;
    DXGI_FORMAT swapFormat = DXGI_FORMAT_UNKNOWN;
    HWND gameWindow = nullptr;

    std::atomic<bool> imguiReady{ false };
    std::atomic<bool> isShuttingDown{ false };
    std::atomic<bool> sawPresent{ false };
    std::atomic<int> presentCallCount{ 0 };
    std::atomic<int> hookPresentHits{ 0 };
    std::atomic<int> hookPresent1Hits{ 0 };

    SRWLOCK renderLock = SRWLOCK_INIT;
    bool showMenu = true;
    bool insertKeyWasDown = false;
    WNDPROC oWndProc = nullptr;
    bool wndProcInstalled = false;

    thread_local bool tlsInExecuteHook = false;
    thread_local bool tlsInPresentRender = false;

    FILE* g_log = nullptr;

    void Log(const char* fmt, ...)
    {
        if (!g_log)
            return;

        va_list args;
        va_start(args, fmt);
        vfprintf(g_log, fmt, args);
        va_end(args);
        fflush(g_log);
    }

    void OpenLog()
    {
        wchar_t path[MAX_PATH] = {};
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&OpenLog),
            &self);
        if (!self)
            return;

        GetModuleFileNameW(self, path, MAX_PATH);
        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash)
            *(slash + 1) = L'\0';
        wcscat_s(path, L"gengine_mod.log");

        char pathA[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, path, -1, pathA, MAX_PATH, nullptr, nullptr);
        fopen_s(&g_log, pathA, "w");
        if (g_log)
            Log("GEngine mod log started\n");
    }

    template<typename T>
    void Release(T*& p)
    {
        if (p)
        {
            p->Release();
            p = nullptr;
        }
    }

    void ReleaseRenderTargets()
    {
        if (!frames)
            return;

        for (UINT i = 0; i < bufferCount; ++i)
        {
            Release(frames[i].RenderTarget);
            Release(frames[i].Allocator);
        }
        delete[] frames;
        frames = nullptr;
        bufferCount = 0;
    }

    void WaitForFenceValue(UINT64 value)
    {
        if (!fence || !fenceEvent || value == 0)
            return;

        if (fence->GetCompletedValue() < value)
        {
            fence->SetEventOnCompletion(value, fenceEvent);
            WaitForSingleObject(fenceEvent, INFINITE);
        }
    }

    void SubmitCommandLists(ID3D12CommandList* list)
    {
        ID3D12CommandList* lists[] = { list };

        if (ownsCommandQueue)
        {
            auto* vtable = *reinterpret_cast<void***>(commandQueue);
            auto fn = reinterpret_cast<ExecuteCommandListsFn>(vtable[kExecuteCommandListsIndex]);
            fn(commandQueue, 1, lists);
        }
        else
        {
            tlsInExecuteHook = true;
            oExecuteCommandLists(commandQueue, 1, lists);
            tlsInExecuteHook = false;
        }
    }

    void ShutdownImGui()
    {
        AcquireSRWLockExclusive(&renderLock);

        if (!imguiReady.load())
        {
            ReleaseSRWLockExclusive(&renderLock);
            return;
        }

        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        if (ImGui::GetCurrentContext())
            ImGui::DestroyContext();

        Release(commandList);
        Release(heapRtv);
        Release(heapSrv);
        ReleaseRenderTargets();
        Release(fence);

        if (fenceEvent)
        {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }

        if (commandQueue)
        {
            commandQueue->Release();
            commandQueue = nullptr;
        }
        ownsCommandQueue = false;

        if (wndProcInstalled && oWndProc && gameWindow)
        {
            SetWindowLongPtrW(gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(oWndProc));
            wndProcInstalled = false;
            oWndProc = nullptr;
        }

        Release(device);
        imguiReady.store(false);
        fenceCounter = 0;
        gameWindow = nullptr;

        ReleaseSRWLockExclusive(&renderLock);
        Log("ImGui shutdown\n");
    }

    LRESULT CALLBACK ModWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (imguiReady.load() && showMenu)
        {
            if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
                return TRUE;
        }

        return CallWindowProcW(oWndProc, hWnd, msg, wParam, lParam);
    }

    void InstallWndProc()
    {
        if (!gameWindow || wndProcInstalled)
            return;

        oWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
            gameWindow,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(ModWndProc)));

        if (oWndProc)
        {
            wndProcInstalled = true;
            Log("WndProc installed\n");
        }
    }

    void UpdateMenuToggle()
    {
        const bool insertDown = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
        if (insertDown && !insertKeyWasDown)
            showMenu = !showMenu;
        insertKeyWasDown = insertDown;
    }

    void PollManualInput()
    {
        if (!gameWindow)
            return;

        ImGuiIO& io = ImGui::GetIO();

        RECT clientRect = {};
        GetClientRect(gameWindow, &clientRect);
        io.DisplaySize = ImVec2(
            static_cast<float>(clientRect.right - clientRect.left),
            static_cast<float>(clientRect.bottom - clientRect.top));

        POINT cursor = {};
        if (GetCursorPos(&cursor) && ScreenToClient(gameWindow, &cursor))
        {
            io.MousePos = ImVec2(static_cast<float>(cursor.x), static_cast<float>(cursor.y));
        }

        if (!showMenu)
            return;

        ClipCursor(nullptr);

        io.MouseDown[0] = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        io.MouseDown[1] = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        io.MouseDown[2] = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;

        io.KeyCtrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        io.KeyShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        io.KeyAlt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

        for (int vk = 0; vk < 256; ++vk)
        {
            if (vk == VK_INSERT)
            {
                io.KeysDown[vk] = false;
                continue;
            }
            io.KeysDown[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
        }
    }

    void InitImGuiStyle()
    {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags = ImGuiConfigFlags_NoMouseCursorChange;
        io.IniFilename = nullptr;
        ImGui::StyleColorsDark();
    }

    void DrawOverlay()
    {
        ImGuiIO& io = ImGui::GetIO();
        io.MouseDrawCursor = showMenu;
        ImGui::NewFrame();

        if (showMenu)
        {
            ImGui::SetNextWindowPos(ImVec2(24.f, 24.f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(420.f, 280.f), ImGuiCond_FirstUseEver);
            ImGui::Begin("GEngine Mod", nullptr, ImGuiWindowFlags_NoCollapse);
            ImGui::TextWrapped("DX12 hook active. Press INSERT to toggle this menu.");
            ImGui::Separator();
            ImGui::Text("Add your mod UI and features here.");
            ImGui::End();
        }

        ImGui::Render();
    }

    bool EnsureDevice(IDXGISwapChain* swapChain)
    {
        if (device)
            return true;

        ID3D12Device* dev = nullptr;
        if (FAILED(swapChain->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))))
            return false;

        device = dev;
        Log("Device captured %p\n", device);
        return true;
    }

    bool EnsureCommandQueue()
    {
        if (commandQueue)
            return true;

        if (!device)
            return false;

        if (presentCallCount.load() < 3)
            return false;

        D3D12_COMMAND_QUEUE_DESC cq = {};
        cq.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        cq.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

        if (FAILED(device->CreateCommandQueue(&cq, IID_PPV_ARGS(&commandQueue))))
        {
            Log("CreateCommandQueue failed\n");
            return false;
        }

        ownsCommandQueue = true;
        Log("Created fallback command queue %p\n", commandQueue);
        return true;
    }

    bool InitFromSwapChain(IDXGISwapChain* swapChain)
    {
        if (imguiReady.load())
            return true;

        if (!EnsureDevice(swapChain) || !EnsureCommandQueue())
            return false;

        DXGI_SWAP_CHAIN_DESC desc = {};
        if (FAILED(swapChain->GetDesc(&desc)) || !desc.OutputWindow || !IsWindow(desc.OutputWindow))
        {
            Log("SwapChain desc/window invalid\n");
            return false;
        }

        gameWindow = desc.OutputWindow;
        bufferCount = desc.BufferCount;
        if (bufferCount < 2)
            bufferCount = 2;

        swapFormat = desc.BufferDesc.Format;

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = bufferCount;
        if (FAILED(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&heapRtv))))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC srvDesc = {};
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.NumDescriptors = 1;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&heapSrv))))
            return false;

        frames = new FrameContext[bufferCount]();

        const UINT rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        auto rtv = heapRtv->GetCPUDescriptorHandleForHeapStart();

        for (UINT i = 0; i < bufferCount; ++i)
        {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frames[i].Allocator))))
                return false;

            if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&frames[i].RenderTarget))))
                return false;

            device->CreateRenderTargetView(frames[i].RenderTarget, nullptr, rtv);
            frames[i].Rtv = rtv;
            rtv.ptr += rtvInc;
        }

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return false;

        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent)
            return false;

        InitImGuiStyle();
        ImGui_ImplWin32_Init(gameWindow);

        const auto cpuSrv = heapSrv->GetCPUDescriptorHandleForHeapStart();
        const auto gpuSrv = heapSrv->GetGPUDescriptorHandleForHeapStart();
        ImGui_ImplDX12_Init(
            device,
            static_cast<int>(bufferCount),
            swapFormat,
            heapSrv,
            cpuSrv,
            gpuSrv);
        ImGui_ImplDX12_CreateDeviceObjects();

        InstallWndProc();

        imguiReady.store(true);
        Log("ImGui ready (buffers=%u, hwnd=%p)\n", bufferCount, gameWindow);
        return true;
    }

    void RenderFrame(IDXGISwapChain* swapChain)
    {
        if (!commandQueue || !imguiReady.load() || isShuttingDown.load())
            return;

        if (tlsInPresentRender)
            return;

        IDXGISwapChain3* sc3 = nullptr;
        if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3))))
            return;

        const UINT idx = sc3->GetCurrentBackBufferIndex();
        sc3->Release();

        if (!frames || idx >= bufferCount)
            return;

        tlsInPresentRender = true;
        AcquireSRWLockExclusive(&renderLock);

        FrameContext& frame = frames[idx];
        WaitForFenceValue(frame.LastFence);

        UpdateMenuToggle();

        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        PollManualInput();
        DrawOverlay();

        if (FAILED(frame.Allocator->Reset()))
        {
            ReleaseSRWLockExclusive(&renderLock);
            tlsInPresentRender = false;
            return;
        }

        if (!commandList)
        {
            if (FAILED(device->CreateCommandList(
                    0,
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    frame.Allocator,
                    nullptr,
                    IID_PPV_ARGS(&commandList))))
            {
                ReleaseSRWLockExclusive(&renderLock);
                tlsInPresentRender = false;
                return;
            }
            commandList->Close();
        }

        if (FAILED(commandList->Reset(frame.Allocator, nullptr)))
        {
            ReleaseSRWLockExclusive(&renderLock);
            tlsInPresentRender = false;
            return;
        }

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = frame.RenderTarget;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;

        commandList->ResourceBarrier(1, &barrier);
        commandList->OMSetRenderTargets(1, &frame.Rtv, FALSE, nullptr);

        ID3D12DescriptorHeap* heaps[] = { heapSrv };
        commandList->SetDescriptorHeaps(1, heaps);

        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), commandList);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        commandList->ResourceBarrier(1, &barrier);
        commandList->Close();

        SubmitCommandLists(commandList);

        const UINT64 signalValue = ++fenceCounter;
        commandQueue->Signal(fence, signalValue);
        frame.LastFence = signalValue;

        ReleaseSRWLockExclusive(&renderLock);
        tlsInPresentRender = false;
    }

    void OnPresent(IDXGISwapChain* swapChain)
    {
        if (isShuttingDown.load())
            return;

        sawPresent.store(true);
        presentCallCount.fetch_add(1);

        EnsureDevice(swapChain);
        EnsureCommandQueue();

        if (!imguiReady.load())
        {
            if (presentCallCount.load() >= kMinPresentCallsBeforeInit)
            {
                AcquireSRWLockExclusive(&renderLock);
                if (!imguiReady.load())
                    InitFromSwapChain(swapChain);
                ReleaseSRWLockExclusive(&renderLock);
            }
            return;
        }

        RenderFrame(swapChain);
    }

    HRESULT WINAPI hkPresent(IDXGISwapChain* self, UINT syncInterval, UINT flags)
    {
        hookPresentHits.fetch_add(1);
        OnPresent(self);
        return oPresent(self, syncInterval, flags);
    }

    HRESULT WINAPI hkPresent1(IDXGISwapChain* self, UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
    {
        hookPresent1Hits.fetch_add(1);
        OnPresent(self);
        return oPresent1(self, syncInterval, flags, params);
    }

    HRESULT WINAPI hkResizeBuffers(
        IDXGISwapChain* self,
        UINT bc,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT swapChainFlags)
    {
        Log("ResizeBuffers %ux%u\n", width, height);
        ShutdownImGui();
        presentCallCount.store(0);
        return oResizeBuffers(self, bc, width, height, format, swapChainFlags);
    }

    void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* self, UINT numLists, ID3D12CommandList* const* lists)
    {
        if (tlsInExecuteHook)
        {
            oExecuteCommandLists(self, numLists, lists);
            return;
        }

        if (!commandQueue && !ownsCommandQueue && sawPresent.load() && !isShuttingDown.load())
        {
            const D3D12_COMMAND_QUEUE_DESC qd = self->GetDesc();
            if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
            {
                ID3D12Device* qdev = nullptr;
                if (SUCCEEDED(self->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&qdev))))
                {
                    if (!device)
                    {
                        device = qdev;
                    }
                    else if (qdev != device)
                    {
                        qdev->Release();
                        oExecuteCommandLists(self, numLists, lists);
                        return;
                    }
                    else
                    {
                        qdev->Release();
                    }

                    self->AddRef();
                    commandQueue = self;
                    ownsCommandQueue = false;
                    Log("Captured game command queue %p\n", commandQueue);
                }
            }
        }

        oExecuteCommandLists(self, numLists, lists);
    }

    bool InstallHooks()
    {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"GEngineModHookClass";

        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;

        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"GEngineMod", WS_OVERLAPPEDWINDOW, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd)
            return false;

        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        {
            DestroyWindow(hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        ID3D12Device* dummyDevice = nullptr;
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dummyDevice))))
        {
            factory->Release();
            DestroyWindow(hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        D3D12_COMMAND_QUEUE_DESC cq = {};
        cq.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* dummyQueue = nullptr;
        if (FAILED(dummyDevice->CreateCommandQueue(&cq, IID_PPV_ARGS(&dummyQueue))))
        {
            dummyDevice->Release();
            factory->Release();
            DestroyWindow(hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 sc = {};
        sc.Width = 1;
        sc.Height = 1;
        sc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 2;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        IDXGISwapChain1* swapChain1 = nullptr;
        const HRESULT hr = factory->CreateSwapChainForHwnd(dummyQueue, hwnd, &sc, nullptr, nullptr, &swapChain1);
        factory->Release();

        if (FAILED(hr))
        {
            dummyQueue->Release();
            dummyDevice->Release();
            DestroyWindow(hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        IDXGISwapChain3* swapChain3 = nullptr;
        const HRESULT hr3 = swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain3));
        swapChain1->Release();

        if (FAILED(hr3))
        {
            dummyQueue->Release();
            dummyDevice->Release();
            DestroyWindow(hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        auto* scVtable = *reinterpret_cast<void***>(swapChain3);
        auto* cqVtable = *reinterpret_cast<void***>(dummyQueue);

        void* presentTarget = scVtable[kPresentIndex];
        void* present1Target = scVtable[kPresent1Index];
        void* resizeTarget = scVtable[kResizeBuffersIndex];
        void* executeTarget = cqVtable[kExecuteCommandListsIndex];

        swapChain3->Release();
        dummyQueue->Release();
        dummyDevice->Release();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);

        if (MH_Initialize() != MH_OK)
        {
            Log("MH_Initialize failed\n");
            return false;
        }

        if (MH_CreateHook(presentTarget, &hkPresent, reinterpret_cast<void**>(&oPresent)) != MH_OK)
            Log("Present hook failed\n");
        if (MH_CreateHook(present1Target, &hkPresent1, reinterpret_cast<void**>(&oPresent1)) != MH_OK)
            Log("Present1 hook failed\n");
        if (MH_CreateHook(resizeTarget, &hkResizeBuffers, reinterpret_cast<void**>(&oResizeBuffers)) != MH_OK)
            Log("ResizeBuffers hook failed\n");
        if (MH_CreateHook(executeTarget, &hkExecuteCommandLists, reinterpret_cast<void**>(&oExecuteCommandLists)) != MH_OK)
            Log("ExecuteCommandLists hook failed\n");

        const bool ok = MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
        Log("Hooks enabled=%d (Present@%p Present1@%p)\n", ok ? 1 : 0, presentTarget, present1Target);
        return ok;
    }
}

bool RenderHook::Init()
{
    OpenLog();

    for (int i = 0; i < 120; ++i)
    {
        if (GetModuleHandleW(L"d3d12.dll") && GetModuleHandleW(L"dxgi.dll"))
            break;
        Sleep(250);
    }

    const bool ok = InstallHooks();
    Log("RenderHook::Init -> %d\n", ok ? 1 : 0);
    return ok;
}

void RenderHook::Shutdown()
{
    isShuttingDown.store(true);
    ShutdownImGui();
    MH_DisableHook(MH_ALL_HOOKS);
    MH_RemoveHook(MH_ALL_HOOKS);
    MH_Uninitialize();

    if (g_log)
    {
        Log("Shutdown (Present hits=%d Present1 hits=%d)\n",
            hookPresentHits.load(),
            hookPresent1Hits.load());
        fclose(g_log);
        g_log = nullptr;
    }
}

bool RenderHook::IsReady()
{
    return imguiReady.load();
}
