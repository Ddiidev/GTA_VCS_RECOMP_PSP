#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <vulkan/vulkan.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr unsigned play_id = 1;
constexpr unsigned adapter_id = 2;
constexpr unsigned backend_id = 3;
struct Adapter {
    std::wstring name;
    std::wstring label;
    std::string vulkan_id;
    std::uint64_t luid{};
};

struct Library {
    HMODULE handle;
    ~Library() { if (handle) FreeLibrary(handle); }
};

std::vector<Adapter> vulkan_adapters;
std::vector<Adapter> dx12_adapters;
std::filesystem::path directory;
HWND adapter_box{};
HWND backend_box{};
HWND adapter_warning{};
std::string vulkan_preference, dx12_preference;
bool has_vulkan{};
bool has_dx12{};
bool selected_dx12{};

std::wstring wide(const std::string &value) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), length);
    return result;
}

bool has_active_display(IDXGIFactory4 *factory, std::uint64_t luid) noexcept {
    if (!factory || luid == 0u) return false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapterByLuid(std::bit_cast<LUID>(luid), IID_PPV_ARGS(&adapter))))
        return false;
    for (UINT index = 0; ; ++index) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        if (FAILED(adapter->EnumOutputs(index, &output))) return false;
        DXGI_OUTPUT_DESC description{};
        if (SUCCEEDED(output->GetDesc(&description)) && description.AttachedToDesktop)
            return true;
    }
}

std::vector<Adapter> discover_vulkan(IDXGIFactory4 *factory) {
    const Library loader{LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    if (!loader.handle) return {};
    const auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(loader.handle, "vkGetInstanceProcAddr"));
    if (!get_proc) return {};
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(get_proc(nullptr, "vkCreateInstance"));
    if (!create) return {};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS) return {};
    struct Instance {
        VkInstance handle;
        PFN_vkDestroyInstance destroy;
        ~Instance() { if (destroy) destroy(handle, nullptr); }
    } owned{instance, reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"))};
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        get_proc(instance, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        get_proc(instance, "vkGetPhysicalDeviceProperties2"));
    const auto queues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        get_proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (!enumerate || !properties || !queues) return {};
    std::uint32_t count{};
    if (enumerate(instance, &count, nullptr) != VK_SUCCESS || !count) return {};
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) != VK_SUCCESS) return {};
    devices.resize(count);
    std::vector<Adapter> result;
    for (const auto device : devices) {
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
        properties(device, &props);
        if (props.properties.apiVersion < VK_API_VERSION_1_1 ||
            props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
        std::uint32_t queue_count{};
        queues(device, &queue_count, nullptr);
        if (!queue_count) continue;
        std::vector<VkQueueFamilyProperties> families(queue_count);
        queues(device, &queue_count, families.data());
        if (!std::any_of(families.begin(), families.begin() + queue_count, [](const auto &queue) {
                return queue.queueCount && (queue.queueFlags & VK_QUEUE_GRAPHICS_BIT);
            })) continue;
        Adapter adapter;
        adapter.name = wide(props.properties.deviceName);
        adapter.label = adapter.name;
        if (props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            adapter.label += L" (dedicada)";
        if (props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            adapter.label += L" (integrada)";
        if (ids.deviceLUIDValid) adapter.luid = std::bit_cast<std::uint64_t>(ids.deviceLUID);
        if (has_active_display(factory, adapter.luid)) adapter.label += L" · saída de vídeo ativa";
        adapter.vulkan_id = "uuid:";
        constexpr char digits[] = "0123456789abcdef";
        for (const auto byte : ids.deviceUUID) {
            adapter.vulkan_id += digits[byte >> 4];
            adapter.vulkan_id += digits[byte & 15];
        }
        result.push_back(std::move(adapter));
    }
    return result;
}

std::vector<Adapter> discover_dx12(IDXGIFactory4 *factory) {
    if (!factory) return {};
    const Library loader{LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    if (!loader.handle) return {};
    const auto create_device = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
        GetProcAddress(loader.handle, "D3D12CreateDevice"));
    if (!create_device) return {};
    std::vector<Adapter> result;
    for (UINT index = 0; ; ++index) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> device;
        if (FAILED(factory->EnumAdapters1(index, &device))) break;
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(device->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            FAILED(create_device(device.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
            continue;
        Adapter adapter;
        adapter.name = description.Description;
        adapter.label = adapter.name;
        adapter.luid = std::bit_cast<std::uint64_t>(description.AdapterLuid);
        if (!adapter.luid) continue;
        if (has_active_display(factory, adapter.luid)) adapter.label += L" · saída de vídeo ativa";
        result.push_back(std::move(adapter));
    }
    return result;
}

const std::vector<Adapter> &visible_adapters() {
    return selected_dx12 ? dx12_adapters : vulkan_adapters;
}

std::string adapter_key(const Adapter &adapter) {
    return selected_dx12 ? "luid:" + std::to_string(adapter.luid) : adapter.vulkan_id;
}

const Adapter *selected_adapter() {
    const auto selection = SendMessageW(adapter_box, CB_GETCURSEL, 0, 0);
    const auto &adapters = visible_adapters();
    return selection > 0 && static_cast<size_t>(selection) <= adapters.size()
        ? &adapters[static_cast<size_t>(selection) - 1] : nullptr;
}

bool matches_preference(const Adapter &adapter, const std::string &preference) {
    if (preference.empty()) return false;
    const auto name = wide(preference);
    if (preference == adapter_key(adapter) || name == adapter.name) return true;
    return selected_dx12 && std::any_of(vulkan_adapters.begin(), vulkan_adapters.end(), [&](const auto &vk) {
        return vk.luid == adapter.luid && (vk.vulkan_id == preference || vk.name == name);
    });
}
void populate_adapters() {
    const auto &preference = selected_dx12 ? dx12_preference : vulkan_preference;
    SendMessageW(adapter_box, CB_RESETCONTENT, 0, 0);
    SendMessageW(adapter_box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Automático (prioriza GPU dedicada)"));
    size_t selected = 0;
    const auto &adapters = visible_adapters();
    for (size_t i = 0; i < adapters.size(); ++i) {
        const auto &adapter = adapters[i];
        SendMessageW(adapter_box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(adapter.label.c_str()));
        if (matches_preference(adapter, preference)) selected = i + 1;
    }
    SendMessageW(adapter_box, CB_SETCURSEL, selected, 0);
    ShowWindow(adapter_warning, selected == 0 && !preference.empty() ? SW_SHOW : SW_HIDE);
}

void start_game(HWND window) {
    if (SendMessageW(adapter_box, CB_GETCURSEL, 0, 0) < 0) return;
    const auto *adapter = selected_adapter();
    const bool dx12 = selected_dx12;
    if (!SetEnvironmentVariableW(L"PSPRECOMP_VULKAN_DEVICE",
                                !dx12 && adapter ? wide(adapter->vulkan_id).c_str() : L"") ||
        !SetEnvironmentVariableW(L"PSPRECOMP_DX12_ADAPTER_LUID",
                                dx12 && adapter ? std::to_wstring(adapter->luid).c_str() : L"") ||
        !SetEnvironmentVariableW(L"PSPRECOMP_GE_BACKEND", dx12 ? L"directx12" : L"vulkan") ||
        !SetEnvironmentVariableW(L"PSPRECOMP_LAUNCHED", L"1")) {
        MessageBoxW(window, L"Não foi possível configurar o renderizador.", L"Vice City Stories", MB_ICONERROR);
        return;
    }

    const auto game = directory / (dx12 ? L"VCSNativeDX12.exe" : L"VCSNative.exe");
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(game.c_str(), nullptr, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, directory.c_str(), &startup, &process)) {
        const auto message = L"Não foi possível iniciar " + game.filename().wstring() + L". Erro do Windows " +
                             std::to_wstring(GetLastError());
        MessageBoxW(window, message.c_str(), L"Vice City Stories", MB_ICONERROR);
        return;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    std::ofstream(directory / L"VCSLauncher.prefs") << "gpu=" << (adapter ? adapter_key(*adapter) : "") << '\n'
        << "backend=" << (dx12 ? "directx12" : "vulkan") << '\n';
    DestroyWindow(window);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE: {
        const auto child = [&](const wchar_t *kind, const wchar_t *text, DWORD style,
                               int x, int y, int width, int height, unsigned id = 0) {
            HWND control = CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style,
                x, y, width, height, window, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), nullptr, nullptr);
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
            return control;
        };
        child(L"STATIC", L"Adaptador gráfico", 0, 20, 20, 390, 22);
        adapter_box = child(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 20, 49, 390, 160, adapter_id);
        adapter_warning = child(L"STATIC", L"A GPU salva não está disponível. Seleção automática ativa.",
                                0, 20, 84, 390, 22);
        child(L"STATIC", L"API gráfica", 0, 20, 116, 390, 22);
        backend_box = child(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 20, 144, 390, 100, backend_id);
        if (has_vulkan)
            SendMessageW(backend_box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Vulkan"));
        if (has_dx12)
            SendMessageW(backend_box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"DirectX 12 (experimental)"));
        SendMessageW(backend_box, CB_SETCURSEL, selected_dx12 && has_vulkan ? 1 : 0, 0);
        populate_adapters();
        child(L"BUTTON", L"Jogar", WS_TABSTOP | BS_DEFPUSHBUTTON, 307, 196, 103, 32, play_id);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wparam) == play_id) start_game(window);
        if (HIWORD(wparam) == CBN_SELCHANGE && LOWORD(wparam) == backend_id) {
            selected_dx12 = has_dx12 && (!has_vulkan || SendMessageW(backend_box, CB_GETCURSEL, 0, 0) == 1);
            populate_adapters();
        }
        if (HIWORD(wparam) == CBN_SELCHANGE && LOWORD(wparam) == adapter_id) {
            const auto *adapter = selected_adapter();
            auto &preference = selected_dx12 ? dx12_preference : vulkan_preference;
            preference = adapter ? adapter_key(*adapter) : "";
            ShowWindow(adapter_warning, SW_HIDE);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show) {
    try {
        SetProcessDPIAware();
        wchar_t path[32768];
        const auto length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (!length || length >= std::size(path)) throw std::runtime_error("Caminho do launcher indisponível.");
        directory = std::filesystem::path(path).parent_path();
        Microsoft::WRL::ComPtr<IDXGIFactory4> dxgi;
        CreateDXGIFactory1(IID_PPV_ARGS(&dxgi));
        if (std::filesystem::is_regular_file(directory / L"VCSNative.exe"))
            vulkan_adapters = discover_vulkan(dxgi.Get());
        if (std::filesystem::is_regular_file(directory / L"VCSNativeDX12.exe"))
            dx12_adapters = discover_dx12(dxgi.Get());
        has_vulkan = !vulkan_adapters.empty();
        has_dx12 = !dx12_adapters.empty();
        if (!has_vulkan && !has_dx12)
            throw std::runtime_error("Nenhum renderizador com executável e GPU compatível foi encontrado.");

        std::ifstream settings(directory / L"VCSLauncher.prefs");
        std::string gpu, backend;
        std::getline(settings, gpu);
        std::getline(settings, backend);
        if (gpu.starts_with("gpu=")) {
            auto &preference = backend == "backend=directx12" ? dx12_preference : vulkan_preference;
            preference = gpu.substr(4);
        }
        selected_dx12 = has_dx12 && (!has_vulkan || backend == "backend=directx12");

        WNDCLASSW cls{};
        cls.lpfnWndProc = window_proc;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        cls.lpszClassName = L"VCSNativeLauncher";
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT bounds{0, 0, 430, 245};
        AdjustWindowRect(&bounds, style, FALSE);
        RegisterClassW(&cls);
        HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, cls.lpszClassName, L"Vice City Stories",
            style, CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top,
            nullptr, nullptr, instance, nullptr);
        if (!window) throw std::runtime_error("Falha ao criar a janela do launcher.");
        ShowWindow(window, show);
        SetFocus(adapter_box);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (message.message == WM_KEYDOWN && message.wParam == VK_RETURN &&
                !SendMessageW(adapter_box, CB_GETDROPPEDSTATE, 0, 0) &&
                !SendMessageW(backend_box, CB_GETDROPPEDSTATE, 0, 0)) {
                start_game(window);
            } else if (!IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return 0;
    } catch (const std::exception &error) {
        MessageBoxW(nullptr, wide(error.what()).c_str(), L"Vice City Stories", MB_ICONERROR);
        return 1;
    }
}
