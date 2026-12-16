#include <windows.h>
#include <PortableDeviceApi.h>
#include <PortableDevice.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Portable.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Search.h>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using winrt::Windows::Devices::Enumeration::DeviceInformation;
using winrt::Windows::Devices::Portable::StorageDevice;
using winrt::Windows::Storage::StorageFolder;

static void stage(const std::wstring& name) {
    std::wcout << L"START " << name << std::endl;
}

static void result(const std::wstring& name, Clock::time_point start, size_t count) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    std::wcout << L"DONE  " << name << L" ms=" << ms.count() << L" count=" << count << std::endl;
}

static bool same(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static std::wstring find_iPhone() {
    stage(L"Find connected iPhone");
    const auto start = Clock::now();
    const auto devices = DeviceInformation::FindAllAsync(StorageDevice::GetDeviceSelector()).get();
    std::vector<std::wstring> ids;
    for (const auto& device : devices) {
        const std::wstring name(device.Name().c_str());
        if (same(name, L"Apple iPhone") || same(name, L"iPhone"))
            ids.emplace_back(device.Id().c_str());
    }
    result(L"Find connected iPhone", start, ids.size());
    if (ids.size() != 1)
        throw std::runtime_error("Connect exactly one unlocked iPhone that appears in File Explorer as Apple iPhone.");
    return ids.front();
}

static void find_winrt_folders(const StorageFolder& parent, const std::wstring& name, int depth,
    std::vector<StorageFolder>& found) {
    if (same(parent.Name().c_str(), name)) {
        found.push_back(parent);
        return;
    }
    if (!depth) return;
    const std::wstring current(parent.Name().c_str());
    // The camera folders under Internal Storage are leaves.
    if (current.size() >= 6 && current.substr(0, 6).find_first_not_of(L"0123456789") == std::wstring::npos)
        return;
    for (const auto& child : parent.GetFoldersAsync().get())
        find_winrt_folders(child, name, depth - 1, found);
}

static void run_winrt(const std::wstring& device, const std::wstring& folder) {
    stage(L"WinRT locate folder");
    auto start = Clock::now();
    std::vector<StorageFolder> found;
    find_winrt_folders(StorageDevice::FromId(winrt::hstring(device)), folder, 3, found);
    result(L"WinRT locate folder", start, found.size());
    if (found.size() != 1) throw std::runtime_error("Could not uniquely locate the requested WinRT folder.");

    stage(L"WinRT first file page");
    start = Clock::now();
    const auto files = found.front().GetFilesAsync(
        winrt::Windows::Storage::Search::CommonFileQuery::DefaultQuery, 0, 64).get();
    result(L"WinRT first file page", start, files.Size());
}

template <typename Interface>
static ComPtr<Interface> create(REFCLSID clsid) {
    ComPtr<Interface> value;
    winrt::check_hresult(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(value.GetAddressOf())));
    return value;
}

static ComPtr<IEnumPortableDeviceObjectIDs> children(IPortableDeviceContent* content, const wchar_t* parent) {
    ComPtr<IEnumPortableDeviceObjectIDs> list;
    winrt::check_hresult(content->EnumObjects(0, parent, nullptr, list.GetAddressOf()));
    return list;
}

static std::vector<std::wstring> next(IEnumPortableDeviceObjectIDs* list, DWORD count) {
    // Next allocates each returned string with CoTaskMemAlloc.
    struct Page {
        std::vector<PWSTR> ids;
        ~Page() { for (auto id : ids) CoTaskMemFree(id); }
    } page{std::vector<PWSTR>(count)};
    DWORD fetched = 0;
    winrt::check_hresult(list->Next(count, page.ids.data(), &fetched));
    std::vector<std::wstring> ids;
    for (DWORD i = 0; i < fetched; ++i) ids.emplace_back(page.ids[i]);
    return ids;
}

static std::wstring read_string(IPortableDeviceValues* values, REFPROPERTYKEY key) {
    LPWSTR name = nullptr;
    if (FAILED(values->GetStringValue(key, &name))) return {};
    std::wstring result(name);
    CoTaskMemFree(name);
    return result;
}

static void find_wpd_folders(IPortableDeviceContent* content, IPortableDeviceProperties* props,
    IPortableDeviceKeyCollection* keys, const wchar_t* parent, const std::wstring& name,
    int depth, std::vector<std::wstring>& found) {
    if (!depth) return;
    auto list = children(content, parent);
    for (;;) {
        const auto ids = next(list.Get(), 32);
        if (depth == 4)
            std::wcout << L"WPD root batch count=" << ids.size() << std::endl;
        if (ids.empty()) break;
        for (const auto& id : ids) {
            ComPtr<IPortableDeviceValues> values;
            winrt::check_hresult(props->GetValues(id.c_str(), keys, values.GetAddressOf()));
            GUID type{};
            const auto typeStatus = values->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &type);
            const auto current = read_string(values.Get(), WPD_OBJECT_NAME);
            const auto original = read_string(values.Get(), WPD_OBJECT_ORIGINAL_FILE_NAME);
            GUID format{};
            const auto formatStatus = values->GetGuidValue(WPD_OBJECT_FORMAT, &format);
            const bool folder = IsEqualGUID(type, WPD_CONTENT_TYPE_FOLDER);
            const bool functional = IsEqualGUID(type, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT);
            const bool wanted = same(current, name) || same(original, name);
            const bool nearRoot = depth >= 3;
            // Log storage/folder objects and immediate device children, without file names.
            if (folder || functional || (nearRoot && FAILED(typeStatus))) {
                wchar_t typeText[40]{};
                wchar_t formatText[40]{};
                if (SUCCEEDED(typeStatus)) StringFromGUID2(type, typeText, 40);
                if (SUCCEEDED(formatStatus)) StringFromGUID2(format, formatText, 40);
                std::wcout << L"WPD tree depth=" << (4 - depth) << L" name=[" << current
                    << L"] original=[" << original << L"] type=" << typeText
                    << L" format=" << formatText << std::endl;
            }
            if (wanted) {
                // This probe only enumerates children. Apple drivers can omit or vary type metadata.
                found.push_back(id);
                continue;
            }
            const auto isMonth = [](const std::wstring& value) {
                return value.size() >= 6 && value.substr(0, 6).find_first_not_of(L"0123456789") == std::wstring::npos;
            };
            if (!isMonth(current) && !isMonth(original) &&
                (functional || folder || nearRoot || FAILED(typeStatus))) {
                find_wpd_folders(content, props, keys, id.c_str(), name, depth - 1, found);
            }
        }
    }
}

static void run_wpd(const std::wstring& deviceId, const std::wstring& folder) {
    stage(L"WPD open device read-only");
    auto start = Clock::now();
    auto device = create<IPortableDevice>(CLSID_PortableDeviceFTM);
    auto client = create<IPortableDeviceValues>(CLSID_PortableDeviceValues);
    winrt::check_hresult(client->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, GENERIC_READ));
    winrt::check_hresult(device->Open(deviceId.c_str(), client.Get()));
    ComPtr<IPortableDeviceContent> content;
    winrt::check_hresult(device->Content(content.GetAddressOf()));
    ComPtr<IPortableDeviceProperties> props;
    winrt::check_hresult(content->Properties(props.GetAddressOf()));
    result(L"WPD open device read-only", start, 1);

    stage(L"WPD locate folder");
    start = Clock::now();
    auto keys = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection);
    winrt::check_hresult(keys->Add(WPD_OBJECT_NAME));
    winrt::check_hresult(keys->Add(WPD_OBJECT_CONTENT_TYPE));
    winrt::check_hresult(keys->Add(WPD_OBJECT_FORMAT));
    winrt::check_hresult(keys->Add(WPD_OBJECT_ORIGINAL_FILE_NAME));
    std::vector<std::wstring> found;
    find_wpd_folders(content.Get(), props.Get(), keys.Get(), WPD_DEVICE_OBJECT_ID, folder, 4, found);
    result(L"WPD locate folder", start, found.size());
    if (found.size() != 1) throw std::runtime_error("Could not uniquely locate the requested WPD folder.");

    stage(L"WPD EnumObjects");
    start = Clock::now();
    auto list = children(content.Get(), found.front().c_str());
    result(L"WPD EnumObjects", start, 1);

    stage(L"WPD first Next");
    start = Clock::now();
    const auto first = next(list.Get(), 1);
    result(L"WPD first Next", start, first.size());

    stage(L"WPD next IDs");
    start = Clock::now();
    const auto more = next(list.Get(), 63);
    result(L"WPD next IDs", start, more.size());

    ComPtr<IPortableDevicePropertiesBulk> bulk;
    std::wcout << L"WPD bulk properties interface=" << (SUCCEEDED(props.As(&bulk)) ? L"yes" : L"no") << std::endl;
    winrt::check_hresult(keys->Add(WPD_OBJECT_SIZE));

    stage(L"WPD metadata for up to 8 IDs");
    start = Clock::now();
    size_t fetched = 0;
    std::vector<std::wstring> ids(first);
    ids.insert(ids.end(), more.begin(), more.end());
    for (const auto& id : ids) {
        ComPtr<IPortableDeviceValues> values;
        winrt::check_hresult(props->GetValues(id.c_str(), keys.Get(), values.GetAddressOf()));
        if (++fetched == 8) break;
    }
    result(L"WPD metadata for up to 8 IDs", start, fetched);
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || (!same(argv[1], L"winrt") && !same(argv[1], L"wpd"))) {
        std::cerr << "Usage: iphone-wpd-probe.exe winrt|wpd CAMERA_FOLDER\n";
        return 2;
    }
    try {
        winrt::init_apartment();
        const auto device = find_iPhone();
        if (same(argv[1], L"winrt")) run_winrt(device, argv[2]);
        else run_wpd(device, argv[2]);
        return 0;
    } catch (const winrt::hresult_error& err) {
        std::wcerr << L"HRESULT=0x" << std::hex << static_cast<unsigned long>(err.code())
                   << L" " << err.message().c_str() << std::endl;
    } catch (const std::exception& err) {
        std::cerr << err.what() << std::endl;
    }
    return 1;
}
