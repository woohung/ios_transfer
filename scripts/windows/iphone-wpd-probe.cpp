#define NOMINMAX
#include <windows.h>
#include <cfgmgr32.h>
#include <bcrypt.h>
#include <propvarutil.h>
#include <PortableDeviceApi.h>
#include <PortableDevice.h>
#include <wrl/client.h>
#include <wrl/implements.h>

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
#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <mutex>
#include <atomic>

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

static std::wstring normalize_serial(std::wstring value) {
    value.erase(std::remove(value.begin(), value.end(), L'-'), value.end());
    return value;
}

static bool matches_serial(const DeviceInformation& device, const std::wstring& serial) {
    const auto props = device.Properties();
    const auto value = props.TryLookup(L"System.Devices.DeviceInstanceId");
    auto instance = value ? std::wstring(winrt::unbox_value_or<winrt::hstring>(value, L"").c_str()) : L"";
    if (instance.empty()) {
        const std::wstring id(device.Id().c_str());
        const auto suffix = id.rfind(L"#{");
        if (id.rfind(L"\\\\?\\", 0) != 0 || suffix == std::wstring::npos) return false;
        instance = id.substr(4, suffix - 4);
        std::replace(instance.begin(), instance.end(), L'#', L'\\');
    }

    for (int level = 0; level != 12; ++level) {
        const auto separator = instance.rfind(L'\\');
        if (_wcsnicmp(instance.c_str(), L"USB\\VID_05AC&", 13) == 0 &&
            separator != std::wstring::npos &&
            same(normalize_serial(instance.substr(separator + 1)), serial)) return true;
        DEVINST node{}, parent{};
        wchar_t id[MAX_DEVICE_ID_LEN]{};
        if (CM_Locate_DevNodeW(&node, instance.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
            CM_Get_Parent(&parent, node, 0) != CR_SUCCESS ||
            CM_Get_Device_IDW(parent, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) break;
        instance = id;
    }
    return false;
}

static std::wstring find_device(const std::wstring& serial) {
    auto keys = winrt::single_threaded_vector<winrt::hstring>({L"System.Devices.DeviceInstanceId"});
    const auto devices = DeviceInformation::FindAllAsync(StorageDevice::GetDeviceSelector(), keys).get();
    std::wstring found;
    for (const auto& device : devices) {
        if (!matches_serial(device, serial)) continue;
        if (!found.empty()) throw std::runtime_error("Several Windows interfaces matched this iPhone.");
        found = device.Id().c_str();
    }
    if (found.empty()) throw std::runtime_error("Windows could not match this iPhone by USB serial.");
    return found;
}

static std::wstring from_hex(const std::string& text) {
    if (text.empty() || text.size() % 2) throw std::runtime_error("Invalid filename.");
    std::string utf8;
    for (size_t i = 0; i < text.size(); i += 2)
        utf8.push_back(static_cast<char>(std::stoul(text.substr(i, 2), nullptr, 16)));
    return std::wstring(winrt::to_hstring(utf8).c_str());
}

struct Target {
    std::wstring name;
    ULONGLONG size;
};

static std::wstring lower(std::wstring name) {
    std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return std::towlower(c); });
    return name;
}

static void json_stage(const char* stageName) {
    std::cout << "{\"stage\":\"" << stageName << "\"}" << std::endl;
}

static void report(size_t id, const char* error = nullptr) {
    std::cout << "{\"id\":\"" << id << "\",\"error\":";
    if (error) std::cout << '"' << error << '"';
    else std::cout << "null";
    std::cout << '}' << std::endl;
}

static std::string hash_resource(IPortableDeviceResources* resources, const std::wstring& id, ULONGLONG size) {
    json_stage("opening the matching file through WPD");
    ComPtr<IStream> stream;
    DWORD optimal = 0;
    winrt::check_hresult(resources->GetStream(id.c_str(), WPD_RESOURCE_DEFAULT, STGM_READ, &optimal,
        stream.GetAddressOf()));
    struct Hash {
        BCRYPT_ALG_HANDLE alg{};
        BCRYPT_HASH_HANDLE hash{};
        ~Hash() {
            if (hash) BCryptDestroyHash(hash);
            if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        }
    } crypto;
    const auto check = [](NTSTATUS status) {
        if (status < 0) throw std::runtime_error("Windows SHA-256 failed.");
    };
    check(BCryptOpenAlgorithmProvider(&crypto.alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0));
    check(BCryptCreateHash(crypto.alg, &crypto.hash, nullptr, 0, nullptr, 0, 0));
    std::vector<UCHAR> buffer(std::max(1UL, std::min(optimal ? optimal : 64UL * 1024, 1024UL * 1024)));
    json_stage("reading the matching file through WPD");
    ULONGLONG total = 0;
    auto nextProgress = Clock::now();
    for (;;) {
        ULONG read = 0;
        const auto status = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &read);
        winrt::check_hresult(status);
        if (!read) break;
        total += read;
        if (total > size) throw std::runtime_error("Windows returned more bytes than expected.");
        check(BCryptHashData(crypto.hash, buffer.data(), read, 0));
        const auto now = Clock::now();
        if (now >= nextProgress) {
            std::cout << "{\"stage\":\"reading the matching file through WPD\",\"bytesRead\":"
                      << total << ",\"bytesTotal\":" << size << '}' << std::endl;
            nextProgress = now + std::chrono::seconds(1);
        }
        if (status == S_FALSE) break;
    }
    if (total != size) throw std::runtime_error("Windows returned fewer bytes than expected.");
    UCHAR digest[32]{};
    check(BCryptFinishHash(crypto.hash, digest, sizeof(digest), 0));
    std::string hash;
    for (auto byte : digest) {
        const char* hex = "0123456789abcdef";
        hash += hex[byte >> 4];
        hash += hex[byte & 15];
    }
    return hash;
}

static void delete_id(IPortableDeviceContent* content, const std::wstring& id) {
    auto ids = create<IPortableDevicePropVariantCollection>(CLSID_PortableDevicePropVariantCollection);
    PROPVARIANT value{};
    winrt::check_hresult(InitPropVariantFromString(id.c_str(), &value));
    const auto added = ids->Add(&value);
    PropVariantClear(&value);
    winrt::check_hresult(added);
    ComPtr<IPortableDevicePropVariantCollection> results;
    const auto status = content->Delete(PORTABLE_DEVICE_DELETE_NO_RECURSION, ids.Get(), results.GetAddressOf());
    winrt::check_hresult(status);
    if (status != S_OK) throw std::runtime_error("Windows did not confirm deletion.");
    if (results) {
        DWORD count = 0;
        winrt::check_hresult(results->GetCount(&count));
        if (count != 1) throw std::runtime_error("Windows returned an unexpected deletion result.");
        PROPVARIANT result{};
        winrt::check_hresult(results->GetAt(0, &result));
        const bool success = result.vt == VT_ERROR && result.scode == S_OK;
        PropVariantClear(&result);
        if (!success) throw std::runtime_error("Windows did not confirm deletion.");
    }
}

struct Candidate {
    std::wstring id;
    ULONGLONG size;
};

using Index = std::unordered_map<std::wstring, std::vector<Candidate>>;

struct ObjectMetadata {
    std::wstring name;
    std::wstring original;
    GUID type{};
    bool hasType = false;

    void merge(IPortableDeviceValues* values) {
        if (auto value = read_string(values, WPD_OBJECT_NAME); !value.empty()) name = std::move(value);
        if (auto value = read_string(values, WPD_OBJECT_ORIGINAL_FILE_NAME); !value.empty()) original = std::move(value);
        GUID value{};
        if (SUCCEEDED(values->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &value))) {
            type = value;
            hasType = true;
        }
    }
};

class MetadataCallback : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IPortableDevicePropertiesBulkCallback, Microsoft::WRL::FtmBase> {
public:
    MetadataCallback() : done(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~MetadataCallback() { if (done) CloseHandle(done); }

    STDMETHODIMP OnStart(REFGUID) noexcept override { return S_OK; }
    STDMETHODIMP OnProgress(REFGUID, IPortableDeviceValuesCollection* collection) noexcept override {
        try {
            std::lock_guard lock(mutex);
            DWORD count = 0;
            winrt::check_hresult(collection->GetCount(&count));
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IPortableDeviceValues> values;
                winrt::check_hresult(collection->GetAt(i, values.GetAddressOf()));
                const auto id = read_string(values.Get(), WPD_OBJECT_ID);
                if (!id.empty()) objects[id].merge(values.Get());
            }
            return S_OK;
        } catch (...) {
            return winrt::to_hresult();
        }
    }

    STDMETHODIMP OnEnd(REFGUID, HRESULT status) noexcept override {
        std::lock_guard lock(mutex);
        result = status;
        SetEvent(done);
        return S_OK;
    }

    HANDLE done{};
    HRESULT result = E_PENDING;
    std::mutex mutex;
    std::unordered_map<std::wstring, ObjectMetadata> objects;
};

static bool unsupported(HRESULT hr) {
    return hr == E_NOTIMPL || hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

static std::vector<ObjectMetadata> metadata_page(IPortableDeviceProperties* properties,
    ComPtr<IPortableDevicePropertiesBulk>& bulk, IPortableDeviceKeyCollection* keys,
    const std::vector<std::wstring>& page) {
    if (bulk) {
        json_stage("reading a batch of camera object names through WPD");
        auto ids = create<IPortableDevicePropVariantCollection>(CLSID_PortableDevicePropVariantCollection);
        for (const auto& id : page) {
            PROPVARIANT value{};
            winrt::check_hresult(InitPropVariantFromString(id.c_str(), &value));
            const auto hr = ids->Add(&value);
            PropVariantClear(&value);
            winrt::check_hresult(hr);
        }
        auto callback = Microsoft::WRL::Make<MetadataCallback>();
        if (!callback || !callback->done) throw std::runtime_error("Could not initialize the Windows metadata callback.");
        GUID context{};
        auto hr = bulk->QueueGetValuesByObjectList(ids.Get(), keys, callback.Get(), &context);
        if (SUCCEEDED(hr)) hr = bulk->Start(context);
        if (SUCCEEDED(hr)) {
            if (WaitForSingleObject(callback->done, 25'000) != WAIT_OBJECT_0)
                winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
            std::lock_guard lock(callback->mutex);
            hr = callback->result;
        }
        if (!unsupported(hr)) {
            winrt::check_hresult(hr);
            std::vector<ObjectMetadata> result;
            std::lock_guard lock(callback->mutex);
            for (const auto& id : page) {
                auto found = callback->objects.find(id);
                if (found == callback->objects.end())
                    throw std::runtime_error("Windows returned an incomplete batch of camera metadata.");
                result.push_back(std::move(found->second));
            }
            return result;
        }
        bulk.Reset();
    }

    json_stage("reading camera object names individually through WPD");
    std::vector<ObjectMetadata> result;
    for (const auto& id : page) {
        ComPtr<IPortableDeviceValues> values;
        winrt::check_hresult(properties->GetValues(id.c_str(), keys, values.GetAddressOf()));
        result.emplace_back().merge(values.Get());
    }
    return result;
}

using MetadataCache = std::unordered_map<std::wstring, ObjectMetadata>;

class CatalogEvents : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IPortableDeviceEventCallback, Microsoft::WRL::FtmBase> {
public:
    STDMETHODIMP OnEvent(IPortableDeviceValues* values) noexcept override {
        GUID event{};
        if (FAILED(values->GetGuidValue(WPD_EVENT_PARAMETER_EVENT_ID, &event)) ||
            !IsEqualGUID(event, WPD_EVENT_OBJECT_REMOVED)) {
            ++revision;
        }
        return S_OK;
    }
    std::atomic<unsigned> revision{0};
};

static void index_folder(IPortableDeviceContent* content, IPortableDeviceProperties* properties,
    ComPtr<IPortableDevicePropertiesBulk>& bulk, IPortableDeviceKeyCollection* keys,
    IPortableDeviceKeyCollection* sizeKey, const wchar_t* parent, Index& index,
    const MetadataCache& prior, MetadataCache& fresh, int depth) {
    auto list = children(content, parent);
    for (;;) {
        json_stage("listing camera object IDs through WPD");
        const auto page = next(list.Get(), 32);
        if (page.empty()) break;

        std::vector<std::wstring> missing;
        for (const auto& id : page)
            if (prior.find(id) == prior.end()) missing.push_back(id);
        if (!missing.empty()) {
            auto metadata = metadata_page(properties, bulk, keys, missing);
            for (size_t i = 0; i < missing.size(); ++i)
                fresh.emplace(missing[i], std::move(metadata[i]));
        }

        for (const auto& id : page) {
            if (const auto existing = prior.find(id); existing != prior.end())
                fresh.emplace(id, existing->second);
            const auto& item = fresh.at(id);
            if (!item.hasType) throw std::runtime_error("Windows did not return the camera object type.");
            if (IsEqualGUID(item.type, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT) ||
                IsEqualGUID(item.type, WPD_CONTENT_TYPE_FOLDER)) {
                if (depth == 0) throw std::runtime_error("Windows returned an unexpected camera folder depth.");
                index_folder(content, properties, bulk, keys, sizeKey, id.c_str(), index, prior, fresh, depth - 1);
                continue;
            }

            const auto name = lower(item.original.empty() ? item.name : item.original);
            if (name.empty()) throw std::runtime_error("Windows did not return a camera filename.");
            auto found = index.find(name);
            if (found == index.end()) continue;
            json_stage("checking a matching camera file");
            ComPtr<IPortableDeviceValues> values;
            winrt::check_hresult(properties->GetValues(id.c_str(), sizeKey, values.GetAddressOf()));
            auto currentName = read_string(values.Get(), WPD_OBJECT_ORIGINAL_FILE_NAME);
            if (currentName.empty()) currentName = read_string(values.Get(), WPD_OBJECT_NAME);
            if (lower(currentName) != name) throw std::runtime_error("Windows camera metadata changed.");
            ULONGLONG size{};
            winrt::check_hresult(values->GetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, &size));
            found->second.push_back({id, size});
        }
    }
}

static void report_wpd_error(size_t id, const char* operation, HRESULT status) {
    std::cout << "{\"id\":\"" << id << "\",\"error\":\"Windows failed while " << operation
              << " (HRESULT 0x" << std::hex << static_cast<unsigned long>(status) << std::dec << ").";
    if (status == HRESULT_FROM_WIN32(ERROR_GEN_FAILURE)) {
        std::cout << " The iPhone or its Windows USB driver did not complete the request.";
    }
    std::cout << "\"}" << std::endl;
}

static void run_delete(const std::wstring& serial) {
    if (serial.empty() || serial.find_first_not_of(L"0123456789abcdefABCDEF") != std::wstring::npos)
        throw std::runtime_error("Invalid iPhone serial.");
    json_stage("finding the iPhone in Windows");
    const auto deviceId = find_device(serial);
    auto device = create<IPortableDevice>(CLSID_PortableDeviceFTM);
    auto client = create<IPortableDeviceValues>(CLSID_PortableDeviceValues);
    winrt::check_hresult(client->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, GENERIC_READ | GENERIC_WRITE));
    winrt::check_hresult(device->Open(deviceId.c_str(), client.Get()));
    ComPtr<IPortableDeviceContent> content;
    winrt::check_hresult(device->Content(content.GetAddressOf()));
    ComPtr<IPortableDeviceProperties> props;
    winrt::check_hresult(content->Properties(props.GetAddressOf()));
    ComPtr<IPortableDeviceResources> resources;
    winrt::check_hresult(content->Transfer(resources.GetAddressOf()));
    auto keys = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection);
    for (const auto& key : {WPD_OBJECT_CONTENT_TYPE, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME})
        winrt::check_hresult(keys->Add(key));
    auto sizeKey = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection);
    for (const auto& key : {WPD_OBJECT_SIZE, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME})
        winrt::check_hresult(sizeKey->Add(key));
    ComPtr<IPortableDevicePropertiesBulk> bulk;
    props.As(&bulk);
    auto events = Microsoft::WRL::Make<CatalogEvents>();
    struct Subscription {
        IPortableDevice* device;
        LPWSTR cookie{};
        ~Subscription() { if (cookie) { device->Unadvise(cookie); CoTaskMemFree(cookie); } }
    } subscription{device.Get()};
    const bool subscribed = events && SUCCEEDED(device->Advise(0, events.Get(), nullptr, &subscription.cookie));
    MetadataCache cache;
    unsigned lastRevision = 0;

    for (;;) {
        std::vector<Target> targets;
        Index index;
        for (std::string line; std::getline(std::cin, line) && !line.empty();) {
            const auto tab = line.find('\t');
            if (tab == std::string::npos) throw std::runtime_error("Invalid delete request.");
            const auto name = lower(from_hex(line.substr(0, tab)));
            const auto size = std::stoull(line.substr(tab + 1));
            targets.push_back({name, size});
            index.try_emplace(name);
        }
        if (targets.empty()) break;

        const auto revision = subscribed ? events->revision.load() : 0;
        if (!subscribed || revision != lastRevision) cache.clear();
        MetadataCache fresh;
        index_folder(content.Get(), props.Get(), bulk, keys.Get(), sizeKey.Get(), WPD_DEVICE_OBJECT_ID, index, cache, fresh, 3);
        if (subscribed && events->revision.load() != revision) {
            throw std::runtime_error("The Windows camera catalog changed during lookup.");
        }
        cache = std::move(fresh);
        lastRevision = revision;
        for (size_t i = 0; i < targets.size(); ++i) {
            const auto& target = targets[i];
            auto& candidates = index.at(target.name);
            if (std::none_of(candidates.begin(), candidates.end(),
                [&](const auto& item) { return item.size == target.size; })) {
                report(i, "Windows did not expose an original with this name and size.");
                continue;
            }
            std::cout << "{\"hashId\":\"" << i << "\"}" << std::endl;
            std::string hash;
            if (!std::getline(std::cin, hash)) return;
            if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != std::string::npos) {
                report(i, "The original could not be verified.");
                continue;
            }
            const char* operation = "reading the verified candidate";
            try {
                std::vector<std::wstring> matched;
                for (const auto& candidate : candidates)
                    if (candidate.size == target.size && hash_resource(resources.Get(), candidate.id, candidate.size) == hash)
                        matched.push_back(candidate.id);
                if (matched.size() != 1) {
                    report(i, "Windows could not verify a unique copy of this original.");
                    continue;
                }
                if (subscribed && events->revision.load() != revision) {
                    report(i, "The Windows camera catalog changed during verification. Try again.");
                    continue;
                }
                operation = "deleting the verified object";
                json_stage("deleting the verified object through WPD");
                delete_id(content.Get(), matched.front());
                report(i);
                candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                    [&](const auto& candidate) { return candidate.id == matched.front(); }), candidates.end());
            } catch (const winrt::hresult_error& error) {
                report_wpd_error(i, operation, error.code());
                cache.clear();
            } catch (const std::exception&) {
                report(i, "Windows could not read the entire original or confirm deletion. Check Photos before retrying.");
                cache.clear();
            }
        }
        std::cout << "{\"done\":true}" << std::endl;
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && same(argv[1], L"delete")) {
        try {
            winrt::init_apartment();
            run_delete(argv[2]);
            return 0;
        } catch (const winrt::hresult_error& error) {
            std::cout << "{\"error\":\"Windows WPD returned HRESULT 0x" << std::hex
                      << static_cast<unsigned long>(error.code()) << ".\"}" << std::endl;
        } catch (const std::exception&) {
            std::cout << "{\"error\":\"Windows could not enumerate or match the connected iPhone.\"}" << std::endl;
        }
        return 1;
    }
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
