#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <combaseapi.h>
#include <bluetoothapis.h>
#include <bluetoothleapis.h>
#include <robuffer.h>
#include <setupapi.h>
#pragma comment(lib, "runtimeobject")
#pragma comment(lib, "windowsapp")
#include <wrl.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>
#include <roapi.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include <windows.devices.bluetooth.advertisement.h>
#include <windows.storage.streams.h>
#include "../../../app.hh"
#include "../../../http.hh"
#include "../../../debug.hh"
#include "../../../runtime.hh"
#include "../bluetooth.hh"
#include "../../../string.hh"
#include "../../../bytes.hh"
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstring>

// Dynamic Bluetooth GATT API loader (no static link deps)
namespace {
  static const GUID BLUETOOTH_LE_DEVICE_INTERFACE_GUID = {
    0x781aee18,
    0x7733,
    0x4ce4,
    {0xad, 0xd0, 0x91, 0xf4, 0x1c, 0x67, 0xb5, 0x92}
  };

  struct GattFns {
    HMODULE mod = nullptr;
    decltype(&BluetoothGATTGetIncludedServices) GetIncludedServices = nullptr;
    decltype(&BluetoothGATTGetDescriptors) GetDescriptors = nullptr;
    decltype(&BluetoothGATTGetDescriptorValue) ReadDescriptor = nullptr;
    decltype(&BluetoothGATTSetDescriptorValue) WriteDescriptor = nullptr;
    decltype(&BluetoothGATTGetServices) GetServices = nullptr;
    decltype(&BluetoothGATTGetCharacteristics) GetCharacteristics = nullptr;
    decltype(&BluetoothGATTGetCharacteristicValue) ReadCharacteristicValue = nullptr;
    decltype(&BluetoothGATTSetCharacteristicValue) WriteCharacteristicValue = nullptr;
    decltype(&BluetoothGATTRegisterEvent) RegisterEvent = nullptr;
    decltype(&BluetoothGATTUnregisterEvent) UnregisterEvent = nullptr;
  };

  static GattFns& gatt() {
    static GattFns fns;
    if (!fns.mod) {
      fns.mod = LoadLibraryA("BluetoothAPIs.dll");
      if (fns.mod) {
        fns.GetIncludedServices = reinterpret_cast<decltype(fns.GetIncludedServices)>(GetProcAddress(fns.mod, "BluetoothGATTGetIncludedServices"));
        fns.GetDescriptors = reinterpret_cast<decltype(fns.GetDescriptors)>(GetProcAddress(fns.mod, "BluetoothGATTGetDescriptors"));
        fns.ReadDescriptor = reinterpret_cast<decltype(fns.ReadDescriptor)>(GetProcAddress(fns.mod, "BluetoothGATTGetDescriptorValue"));
        fns.WriteDescriptor = reinterpret_cast<decltype(fns.WriteDescriptor)>(GetProcAddress(fns.mod, "BluetoothGATTSetDescriptorValue"));
        fns.GetServices = reinterpret_cast<decltype(fns.GetServices)>(GetProcAddress(fns.mod, "BluetoothGATTGetServices"));
        fns.GetCharacteristics = reinterpret_cast<decltype(fns.GetCharacteristics)>(GetProcAddress(fns.mod, "BluetoothGATTGetCharacteristics"));
        fns.ReadCharacteristicValue = reinterpret_cast<decltype(fns.ReadCharacteristicValue)>(GetProcAddress(fns.mod, "BluetoothGATTGetCharacteristicValue"));
        fns.WriteCharacteristicValue = reinterpret_cast<decltype(fns.WriteCharacteristicValue)>(GetProcAddress(fns.mod, "BluetoothGATTSetCharacteristicValue"));
        fns.RegisterEvent = reinterpret_cast<decltype(fns.RegisterEvent)>(GetProcAddress(fns.mod, "BluetoothGATTRegisterEvent"));
        fns.UnregisterEvent = reinterpret_cast<decltype(fns.UnregisterEvent)>(GetProcAddress(fns.mod, "BluetoothGATTUnregisterEvent"));
      }
    }
    return fns;
  }

  static inline bool isLoadedGatt() {
    auto &f = gatt();
    return f.mod && f.GetServices && f.GetCharacteristics && f.ReadCharacteristicValue && f.WriteCharacteristicValue && f.RegisterEvent && f.UnregisterEvent;
  }

  static inline std::string guidToString(const GUID& g) {
    char buf[37];
    snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      (unsigned) g.Data1, g.Data2, g.Data3,
      g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    // to lower
    for (int i = 0; i < 36; ++i) buf[i] = (char) ::tolower((unsigned char) buf[i]);
    return std::string(buf);
  }

  static inline GUID bthLeUuidToGuid(const BTH_LE_UUID& uuid) {
    if (!uuid.IsShortUuid) {
      return uuid.Value.LongUuid;
    }

    return GUID {
      static_cast<unsigned long>(uuid.Value.ShortUuid),
      0x0000,
      0x1000,
      {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}
    };
  }

  static inline std::string bthLeUuidToString(const BTH_LE_UUID& uuid) {
    return guidToString(bthLeUuidToGuid(uuid));
  }
}

using oro::runtime::core::services::Bluetooth;
using oro::runtime::String;
using oro::runtime::Vector;
using oro::runtime::Map;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Callback;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;
using ABI::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementReceivedEventArgs;
using ABI::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcher;
using ABI::Windows::Devices::Bluetooth::Advertisement::IBluetoothLEAdvertisementWatcher;
using ABI::Windows::Devices::Bluetooth::Advertisement::IBluetoothLEAdvertisementReceivedEventArgs;
using ABI::Windows::Devices::Bluetooth::Advertisement::IBluetoothLEAdvertisement;
using ABI::Windows::Devices::Bluetooth::Advertisement::IBluetoothLEManufacturerData;
using ABI::Windows::Devices::Bluetooth::Advertisement::BluetoothLEScanningMode_Active;
using ABI::Windows::Foundation::ITypedEventHandler;
using ABI::Windows::Foundation::Collections::IVector;
using ABI::Windows::Storage::Streams::IBuffer;
using Windows::Storage::Streams::IBufferByteAccess;
namespace JSON = oro::runtime::JSON;
namespace bytes = oro::runtime::bytes;
namespace http = oro::runtime::http;

using AdvertisementStoppedHandler = ABI::Windows::Foundation::ITypedEventHandler<
  BluetoothLEAdvertisementWatcher*,
  ABI::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcherStoppedEventArgs*
>;

using AdvertisementReceivedHandler = ABI::Windows::Foundation::ITypedEventHandler<
  BluetoothLEAdvertisementWatcher*,
  BluetoothLEAdvertisementReceivedEventArgs*
>;

namespace {
  static String instanceId (const BTH_LE_GATT_SERVICE& service) {
    return Bluetooth::attributeId(bthLeUuidToString(service.ServiceUuid), std::to_string(service.AttributeHandle));
  }

  static String instanceId (const BTH_LE_GATT_CHARACTERISTIC& characteristic) {
    return Bluetooth::attributeId(bthLeUuidToString(characteristic.CharacteristicUuid), std::to_string(characteristic.AttributeHandle));
  }

  class WindowsBackend final : public Bluetooth::Backend {
    Bluetooth& svc;
    // Pending chooser state
    bool choosing = false;
    std::set<String> watched;
    Map<String, Map<String, BTH_LE_GATT_SERVICE>> includedServices;
    std::string pendingSeq;
    oro::runtime::core::Service::Callback pendingCb = nullptr;
    // Connected device handles by normalized deviceId
    std::unordered_map<std::string, HANDLE> connections;
    Bluetooth::ParsedRequestDeviceOptions requestFilters;
    bool watcherStarted = false;
    bool watcherHandlerRegistered = false;
    bool roInitializedByBackend = false;
    std::jthread discoveryTimeoutThread;
    EventRegistrationToken watcherToken{}, stoppedToken{};
    bool stoppedHandlerRegistered = false;
    ComPtr<IBluetoothLEAdvertisementWatcher> watcher;
    ComPtr<AdvertisementReceivedHandler> watcherHandler;

  public:
    WindowsBackend(Bluetooth& service) : svc(service) {}
    ~WindowsBackend() override {
      stopDiscoveryTimeout();
      stopWatcher();

      if (!subscriptions.empty()) {
        auto &f = gatt();
        if (f.UnregisterEvent) {
          for (const auto& entry : subscriptions) {
            if (entry.second.first) {
              f.UnregisterEvent(entry.second.first, BLUETOOTH_GATT_FLAG_NONE);
            }
          }
        }
        subscriptions.clear();
      }

      for (const auto& entry : connections) {
        if (entry.second && entry.second != INVALID_HANDLE_VALUE) {
          CloseHandle(entry.second);
        }
      }
      connections.clear();

      if (roInitializedByBackend) {
        RoUninitialize();
      }
    }

    static std::string bluetoothAddressToString(UINT64 address) {
      char buf[18];
      snprintf(buf, sizeof(buf), "%02llX:%02llX:%02llX:%02llX:%02llX:%02llX",
        (address >> 40) & 0xFF,
        (address >> 32) & 0xFF,
        (address >> 24) & 0xFF,
        (address >> 16) & 0xFF,
        (address >> 8) & 0xFF,
        address & 0xFF);
      return std::string(buf);
    }

    static std::string hstringToUtf8(const HString& hstr) {
      unsigned int len = 0;
      const wchar_t* buffer = hstr.GetRawBuffer(&len);
      if (!buffer || len == 0) return std::string();
      return oro::runtime::string::convertWStringToString(
        oro::runtime::WString(buffer, len)
      );
    }

    HRESULT ensureWatcherStarted() {
      if (watcherStarted) return S_OK;
      if (!roInitializedByBackend) {
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return hr;
        roInitializedByBackend = SUCCEEDED(hr);
      }

      HStringReference className(RuntimeClass_Windows_Devices_Bluetooth_Advertisement_BluetoothLEAdvertisementWatcher);
      ComPtr<IActivationFactory> factory;
      HRESULT hr = RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&factory));
      if (FAILED(hr)) return hr;

      ComPtr<IInspectable> inspectable;
      hr = factory->ActivateInstance(&inspectable);
      if (FAILED(hr)) return hr;

      hr = inspectable.As(&watcher);
      if (FAILED(hr)) return hr;

      hr = watcher->put_ScanningMode(BluetoothLEScanningMode_Active);
      if (FAILED(hr)) {
        watcher.Reset();
        return hr;
      }

      watcherHandler = Callback<AdvertisementReceivedHandler>(
        [this](IBluetoothLEAdvertisementWatcher*, IBluetoothLEAdvertisementReceivedEventArgs* args) -> HRESULT {
          this->handleAdvertisement(args);
          return S_OK;
        }
      );
      if (!watcherHandler) {
        watcher.Reset();
        return E_FAIL;
      }

      hr = watcher->add_Received(watcherHandler.Get(), &watcherToken);
      if (FAILED(hr)) {
        watcherHandler.Reset();
        watcher.Reset();
        return hr;
      }
      watcherHandlerRegistered = true;

      auto stopped = Callback<AdvertisementStoppedHandler>(
        [this](IBluetoothLEAdvertisementWatcher* sender, ABI::Windows::Devices::Bluetooth::Advertisement::IBluetoothLEAdvertisementWatcherStoppedEventArgs*) -> HRESULT {
          ComPtr<IBluetoothLEAdvertisementWatcher> source(sender);
          svc.loop.dispatch([this, source] {
            if (watcher.Get() != source.Get()) return;
            for (const auto& address : watched) svc.watchEnded(address);
            watched.clear();
            if (choosing) cancelRequest("", [](auto, auto, auto) {});
            stopWatcher();
          });
          return S_OK;
        }
      );
      hr = stopped ? watcher->add_Stopped(stopped.Get(), &stoppedToken) : E_OUTOFMEMORY;
      if (SUCCEEDED(hr)) {
        stoppedHandlerRegistered = true;
        hr = watcher->Start();
      }
      if (FAILED(hr)) {
        stopWatcher();
        return hr;
      }
      watcherStarted = true;
      return S_OK;
    }

    void stopWatcher() {
      if (!watcher) return;
      if (stoppedHandlerRegistered) {
        watcher->remove_Stopped(stoppedToken);
        stoppedHandlerRegistered = false;
      }
      if (watcherStarted) {
        watcher->Stop();
      }
      if (watcherHandlerRegistered) {
        watcher->remove_Received(watcherToken);
      }
      watcher.Reset();
      watcherHandler.Reset();
      watcherStarted = false;
      watcherHandlerRegistered = false;
    }

    void stopDiscoveryTimeout() {
      if (discoveryTimeoutThread.joinable()) {
        discoveryTimeoutThread.request_stop();
        discoveryTimeoutThread.join();
      }
    }

    void handleAdvertisement(IBluetoothLEAdvertisementReceivedEventArgs* args) {
      UINT64 address = 0;
      if (FAILED(args->get_BluetoothAddress(&address))) return;

      int16_t rssi = 0;
      args->get_RawSignalStrengthInDBm(&rssi);

      ComPtr<IBluetoothLEAdvertisement> advertisement;
      if (FAILED(args->get_Advertisement(&advertisement)) || !advertisement) return;

      HString localName;
      advertisement->get_LocalName(localName.GetAddressOf());
      std::string name = hstringToUtf8(localName);

      std::vector<std::string> services;
      ComPtr<IVector<GUID>> serviceUuids;
      if (SUCCEEDED(advertisement->get_ServiceUuids(&serviceUuids)) && serviceUuids) {
        unsigned int size = 0;
        serviceUuids->get_Size(&size);
        for (unsigned int i = 0; i < size; ++i) {
          GUID guid{};
          if (SUCCEEDED(serviceUuids->GetAt(i, &guid))) {
            services.push_back(guidToString(guid));
          }
        }
      }

      std::vector<std::pair<uint16_t, std::vector<uint8_t>>> manufacturer;
      ComPtr<IVector<ABI::Windows::Devices::Bluetooth::Advertisement::BluetoothLEManufacturerData*>> manufVector;
      if (SUCCEEDED(advertisement->get_ManufacturerData(&manufVector)) && manufVector) {
        unsigned int count = 0;
        manufVector->get_Size(&count);
        for (unsigned int i = 0; i < count; ++i) {
          ComPtr<IBluetoothLEManufacturerData> manuf;
          if (FAILED(manufVector->GetAt(i, &manuf)) || !manuf) continue;
          uint16_t companyId = 0;
          if (FAILED(manuf->get_CompanyId(&companyId))) continue;
          ComPtr<IBuffer> buffer;
          if (FAILED(manuf->get_Data(&buffer)) || !buffer) {
            manufacturer.emplace_back(companyId, std::vector<uint8_t>{});
            continue;
          }
          UINT32 len = 0;
          buffer->get_Length(&len);
          std::vector<uint8_t> bytes(len);
          if (len > 0) {
            ComPtr<IBufferByteAccess> byteAccess;
            if (SUCCEEDED(buffer.As(&byteAccess)) && byteAccess) {
              BYTE* raw = nullptr;
              if (SUCCEEDED(byteAccess->Buffer(&raw)) && raw) {
                memcpy(bytes.data(), raw, len);
              }
            }
          }
          manufacturer.emplace_back(companyId, std::move(bytes));
        }
      }

      namespace adv = ABI::Windows::Devices::Bluetooth::Advertisement;
      Map<String, Vector<uint8_t>> serviceData;
      std::optional<int> txPower, appearance;
      ComPtr<IVector<adv::BluetoothLEAdvertisementDataSection*>> sections;
      if (SUCCEEDED(advertisement->get_DataSections(&sections)) && sections) {
        unsigned int count = 0;
        sections->get_Size(&count);
        for (unsigned int i = 0; i < count; ++i) {
          ComPtr<adv::IBluetoothLEAdvertisementDataSection> section;
          BYTE type = 0;
          if (FAILED(sections->GetAt(i, &section)) || FAILED(section->get_DataType(&type))) continue;
          const unsigned int width = type == 0x16 ? 2 : type == 0x20 ? 4 : type == 0x21 ? 16 : 0;
          ComPtr<IBuffer> data;
          ComPtr<IBufferByteAccess> access;
          UINT32 size = 0;
          BYTE* bytes = nullptr;
          if ((!width && type != 0x0a && type != 0x19) || FAILED(section->get_Data(&data)) || !data || FAILED(data->get_Length(&size)) ||
              size < width || FAILED(data.As(&access)) || FAILED(access->Buffer(&bytes)) || !bytes) continue;
          if (type == 0x0a) {
            if (size == 1) txPower = static_cast<int8_t>(bytes[0]);
            continue;
          }
          if (type == 0x19) {
            if (size == 2) appearance = bytes[0] | (bytes[1] << 8);
            continue;
          }
          String uuid;
          for (unsigned int j = 0; j < width; ++j) {
            if (width == 16 && (j == 4 || j == 6 || j == 8 || j == 10)) uuid += "-";
            char pair[3];
            snprintf(pair, sizeof(pair), "%02x", bytes[width - j - 1]);
            uuid += pair;
          }
          serviceData.emplace(Bluetooth::normalizeUUID(uuid), Vector<uint8_t>(bytes + width, bytes + size));
        }
      }
      const auto deviceId = normalizeMac(bluetoothAddressToString(address));
      svc.loop.dispatch([this, deviceId, name, rssi, services, manufacturer, serviceData, txPower, appearance] {
        processDeviceCandidate(deviceId, name, rssi, services, manufacturer, serviceData, txPower, appearance);
      });
    }

    void processDeviceCandidate(
      const std::string& id,
      const std::string& name,
      int rssi,
      const std::vector<std::string>& servicesIn,
      const std::vector<std::pair<uint16_t, std::vector<uint8_t>>>& manufacturerVec,
      const Map<String, Vector<uint8_t>>& serviceData,
      std::optional<int> txPower, std::optional<int> appearance
    ) {
      if (!choosing && !watched.contains(id)) return;

      Vector<String> services;
      services.reserve(servicesIn.size());
      for (const auto& s : servicesIn) {
        services.push_back(Bluetooth::normalizeUUID(String(s.c_str())));
      }

      Map<uint16_t, Vector<uint8_t>> manufacturer;
      for (const auto& entry : manufacturerVec) {
        Vector<uint8_t> bytes;
        bytes.reserve(entry.second.size());
        for (auto b : entry.second) bytes.push_back(b);
        manufacturer[entry.first] = std::move(bytes);
      }

      if (watched.contains(id)) svc.advertisement({id, name, services, manufacturer, serviceData, rssi, txPower, appearance});
      if (!choosing || !Bluetooth::anyFilterMatches(requestFilters, String(name.c_str()), services, manufacturer, serviceData)) {
        return;
      }

      svc.discovered(pendingSeq, {id, name, services, manufacturer, serviceData});
    }

    void getAvailability(const std::string& seq, const oro::runtime::core::Service::Callback cb) const override {
      const bool allowed = svc.context.getRuntime()->hasPermission("bluetooth");
      bool available = false;

      // Dynamically probe classic Bluetooth radio presence without a static
      // BluetoothApis import-library dependency.
      HMODULE bth = LoadLibraryA("BluetoothApis.dll");
      if (bth) {
        BLUETOOTH_FIND_RADIO_PARAMS params{ sizeof(BLUETOOTH_FIND_RADIO_PARAMS) };
        using PFN_BluetoothFindFirstRadio = decltype(&BluetoothFindFirstRadio);
        using PFN_BluetoothFindNextRadio = decltype(&BluetoothFindNextRadio);
        using PFN_BluetoothFindRadioClose = decltype(&BluetoothFindRadioClose);

        auto pFirst = reinterpret_cast<PFN_BluetoothFindFirstRadio>(GetProcAddress(bth, "BluetoothFindFirstRadio"));
        auto pNext = reinterpret_cast<PFN_BluetoothFindNextRadio>(GetProcAddress(bth, "BluetoothFindNextRadio"));
        auto pClose = reinterpret_cast<PFN_BluetoothFindRadioClose>(GetProcAddress(bth, "BluetoothFindRadioClose"));
        if (pFirst && pNext && pClose) {
          HANDLE hRadio = nullptr; HBLUETOOTH_RADIO_FIND hFind = pFirst(&params, &hRadio);
          if (hFind) {
            // Found at least one radio
            available = true;
            if (hRadio) CloseHandle(hRadio);
            // Close search handle
            pClose(hFind);
          }
        }
        FreeLibrary(bth);
      }

    JSON::Object json = JSON::Object::Entries {{
      "data", JSON::Object::Entries {{"available", allowed && available}}
    }};
    cb(seq, json, oro::runtime::QueuedResponse{});
  }

    // Minimal requestDevice: enumerate remembered/connected/authenticated devices via classic APIs and emit chooser events.
    void requestDevice(const std::string& seq, const JSON::Any& options, const oro::runtime::core::Service::Callback cb) override {
      auto matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::All;
      if (auto runtime = svc.context.getRuntime()) {
        const auto& cfg = runtime->userConfig;
        if (cfg.contains("web_bluetooth_services_match")) {
          auto mode = oro::runtime::string::toLowerCase(cfg.at("web_bluetooth_services_match"));
          if (mode == "any") {
            matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::Any;
          }
        }
      }

      JSON::Object error;
      if (!Bluetooth::parseRequestDeviceOptions(options, requestFilters, &error, matchMode)) {
        cb(seq, JSON::Object::Entries {{"err", error}}, oro::runtime::QueuedResponse{});
        return;
      }
      if (!svc.context.getRuntime()->hasPermission("bluetooth")) {
        JSON::Object json = JSON::Object::Entries {{
          "err",
          JSON::Object::Entries {{
            {"type", "NotAllowedError"},
            {"message", "Bluetooth permission is disabled by runtime configuration"}
          }}
        }};
        return cb(seq, json, oro::runtime::QueuedResponse{});
      }


      int timeoutMs = requestFilters.timeoutMs;
      if (timeoutMs <= 0) {
        if (auto runtime = svc.context.getRuntime()) {
          const auto& cfg = runtime->userConfig;
          if (cfg.contains("web_bluetooth_timeout_ms")) {
            try { timeoutMs = std::stoi(cfg.at("web_bluetooth_timeout_ms")); }
            catch (...) { timeoutMs = -1; }
          }
        }
      }
      if (timeoutMs <= 0) timeoutMs = 15000;

      choosing = true; pendingSeq = seq; pendingCb = cb;

      svc.chooserStarted(seq);

      stopDiscoveryTimeout();
      discoveryTimeoutThread = std::jthread([this, timeoutMs](std::stop_token token) {
        const auto deadline = std::chrono::steady_clock::now() +
          std::chrono::milliseconds(timeoutMs);
        while (!token.stop_requested() && std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (token.stop_requested()) {
          return;
        }

        svc.loop.dispatch([this, token]() {
          if (token.stop_requested()) return;
          if (!choosing) return;
          choosing = false;
          if (!pendingSeq.empty() && pendingCb) {
            JSON::Object err = JSON::Object::Entries {{
              {"type", "NotFoundError"},
              {"message", "Timed out"}
            }};
            pendingCb(pendingSeq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
            pendingSeq.clear();
            pendingCb = nullptr;
          }
          if (watched.empty()) stopWatcher();
        });
      });

      if (FAILED(ensureWatcherStarted())) {
        stopDiscoveryTimeout();
        choosing = false;
        pendingCb = nullptr;
        pendingSeq.clear();
        cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
          {"type", "NotFoundError"}, {"message", "Bluetooth LE discovery is unavailable"}
        }}}, {});
      }
    }

    static inline std::string normalizeMac(const std::string& mac) {
      std::string s; s.reserve(mac.size());
      for (auto c : mac) { if (c != ':' && c != '-') s.push_back((char) ::toupper((unsigned char)c)); }
      return s;
    }

    static inline std::string subscriptionKey(
      const std::string& deviceId,
      const std::string& serviceUuid,
      const std::string& characteristicUuid
    ) {
      return normalizeMac(deviceId) + "|" +
        serviceUuid + "|" + characteristicUuid;
    }

    static inline std::wstring toLower(const std::wstring& in) {
      std::wstring out; out.resize(in.size());
      for (size_t i = 0; i < in.size(); ++i) out[i] = (WCHAR) ::towlower(in[i]);
      return out;
    }

    static std::wstring findBleDevicePath(const std::string& macRaw) {
      const std::string mac = normalizeMac(macRaw);
      HMODULE setup = LoadLibraryA("Setupapi.dll");
      if (!setup) {
        return L"";
      }
      using PFN_SetupDiGetClassDevsW = decltype(&SetupDiGetClassDevsW);
      using PFN_SetupDiEnumDeviceInterfaces = decltype(&SetupDiEnumDeviceInterfaces);
      using PFN_SetupDiGetDeviceInterfaceDetailW = decltype(&SetupDiGetDeviceInterfaceDetailW);
      using PFN_SetupDiDestroyDeviceInfoList = decltype(&SetupDiDestroyDeviceInfoList);
      auto pGetClass = reinterpret_cast<PFN_SetupDiGetClassDevsW>(GetProcAddress(setup, "SetupDiGetClassDevsW"));
      auto pEnum = reinterpret_cast<PFN_SetupDiEnumDeviceInterfaces>(GetProcAddress(setup, "SetupDiEnumDeviceInterfaces"));
      auto pDetail = reinterpret_cast<PFN_SetupDiGetDeviceInterfaceDetailW>(GetProcAddress(setup, "SetupDiGetDeviceInterfaceDetailW"));
      auto pDestroy = reinterpret_cast<PFN_SetupDiDestroyDeviceInfoList>(GetProcAddress(setup, "SetupDiDestroyDeviceInfoList"));
      if (!pGetClass || !pEnum || !pDetail || !pDestroy) { FreeLibrary(setup); return L""; }

      HDEVINFO devs = pGetClass(&BLUETOOTH_LE_DEVICE_INTERFACE_GUID, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
      if (devs == INVALID_HANDLE_VALUE) { FreeLibrary(setup); return L""; }

      std::wstring found;
      for (DWORD i = 0; ; ++i) {
        SP_DEVICE_INTERFACE_DATA ifdata{}; ifdata.cbSize = sizeof(ifdata);
        if (!pEnum(devs, nullptr, &BLUETOOTH_LE_DEVICE_INTERFACE_GUID, i, &ifdata)) break;
        DWORD required = 0;
        pDetail(devs, &ifdata, nullptr, 0, &required, nullptr);
        if (required == 0) continue;
        std::vector<unsigned char> buf; buf.resize(required);
        auto detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!pDetail(devs, &ifdata, detail, required, nullptr, nullptr)) continue;
        std::wstring path(detail->DevicePath);
        std::wstring low = toLower(path);
        std::string macLower = mac; for (auto& c : macLower) c = (char) ::tolower((unsigned char) c);
        std::wstring wmac(macLower.begin(), macLower.end());
        if (low.find(wmac) != std::wstring::npos) { found = path; break; }
      }

      pDestroy(devs);
      FreeLibrary(setup);
      return found;
    }

    void gattConnect(const std::string& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
      const std::wstring path = findBleDevicePath(deviceId);
      if (path.empty()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device path not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NetworkError"},
          {"message", "Failed to open device"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      const auto key = normalizeMac(deviceId);
      const auto existing = connections.find(key);
      if (existing != connections.end()) {
        if (existing->second && existing->second != INVALID_HANDLE_VALUE) {
          CloseHandle(existing->second);
        }
        connections.erase(existing);
      }
      connections[key] = h;
      cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
    }

    void gattDisconnect(const std::string& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
      const auto key = normalizeMac(deviceId);
      includedServices.erase(key);
      // Unregister any subscriptions for this device
      for (auto it = subscriptions.begin(); it != subscriptions.end(); ) {
        if (it->first.rfind(key + "|", 0) == 0) {
          auto &f = gatt();
          if (f.UnregisterEvent && it->second.first) {
            f.UnregisterEvent(it->second.first, BLUETOOTH_GATT_FLAG_NONE);
          }
          it = subscriptions.erase(it);
        } else {
          ++it;
        }
      }
      auto it = connections.find(key);
      if (it != connections.end()) {
        if (it->second && it->second != INVALID_HANDLE_VALUE) CloseHandle(it->second);
        connections.erase(it);
      }
      svc.disconnected(deviceId);
      JSON::Object j = JSON::Object::Entries {{"data", JSON::Object {}}};
      cb(seq, j, oro::runtime::QueuedResponse{});
    }
    void gattGetPrimaryServices(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceFilter, const oro::runtime::core::Service::Callback cb) override {
      auto it = connections.find(normalizeMac(deviceId));
      if (it == connections.end()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device not connected"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      if (!isLoadedGatt()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotSupportedError"},
          {"message", "Bluetooth GATT API unavailable"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      auto &f = gatt();
      USHORT count = 0;
      HRESULT hr = f.GetServices(it->second, 0, nullptr, &count, BLUETOOTH_GATT_FLAG_NONE);
      if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "GetServices failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      std::vector<BTH_LE_GATT_SERVICE> svcs;
      svcs.resize(count);
      if (count > 0) {
        hr = f.GetServices(it->second, count, svcs.data(), &count, BLUETOOTH_GATT_FLAG_NONE);
        if (FAILED(hr)) {
          JSON::Object err = JSON::Object::Entries {{
            {"type", "OperationError"},
            {"message", "GetServices failed"}
          }};
          return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        }
      }
      JSON::Array arr;
      const bool hasFilter = !serviceFilter.empty();
      for (auto &s : svcs) {
        const auto u = bthLeUuidToString(s.ServiceUuid);
        if (!hasFilter || u == serviceFilter) {
          arr.push(instanceId(s));
        }
      }
      if (hasFilter && arr.size() == 0) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Service not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      cb(seq, JSON::Object::Entries {{
        "data",
        JSON::Object::Entries {{
          {"services", arr}
        }}
      }}, oro::runtime::QueuedResponse{});
    }

    void serviceGetCharacteristics(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceUuid, const std::string&, const oro::runtime::core::Service::Callback cb) override {
      auto it = connections.find(normalizeMac(deviceId));
      if (it == connections.end()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device not connected"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      if (!isLoadedGatt()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotSupportedError"},
          {"message", "Bluetooth GATT API unavailable"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      auto &f = gatt();
      // Find the requested service
      USHORT count = 0;
      HRESULT hr = f.GetServices(it->second, 0, nullptr, &count, BLUETOOTH_GATT_FLAG_NONE);
      if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "GetServices failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      std::vector<BTH_LE_GATT_SERVICE> svcs;
      svcs.resize(count);
      if (count > 0) {
        hr = f.GetServices(it->second, count, svcs.data(), &count, BLUETOOTH_GATT_FLAG_NONE);
        if (FAILED(hr)) {
          JSON::Object err = JSON::Object::Entries {{
            {"type", "OperationError"},
            {"message", "GetServices failed"}
          }};
          return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        }
      }
      for (const auto& [id, child] : includedServices[normalizeMac(deviceId)]) svcs.push_back(child);
      BTH_LE_GATT_SERVICE* target = nullptr;
      for (auto &s : svcs) {
        if (instanceId(s) == serviceUuid) {
          target = &s;
          break;
        }
      }
      if (!target) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Service not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      // Get characteristics for target service
      USHORT cc = 0;
      hr = f.GetCharacteristics(it->second, target, 0, nullptr, &cc, BLUETOOTH_GATT_FLAG_NONE);
      if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "GetCharacteristics failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      std::vector<BTH_LE_GATT_CHARACTERISTIC> clist;
      clist.resize(cc);
      if (cc > 0) {
        hr = f.GetCharacteristics(it->second, target, cc, clist.data(), &cc, BLUETOOTH_GATT_FLAG_NONE);
        if (FAILED(hr)) {
          JSON::Object err = JSON::Object::Entries {{
            {"type", "OperationError"},
            {"message", "GetCharacteristics failed"}
          }};
          return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        }
      }
      JSON::Array arr;
      JSON::Object propsMap;
      for (auto &c : clist) {
        const auto id = instanceId(c);
        arr.push(id);
        JSON::Object props = JSON::Object::Entries {{
          {"broadcast", (bool) c.IsBroadcastable},
          {"read", (bool) c.IsReadable},
          {"writeWithoutResponse", (bool) c.IsWritableWithoutResponse},
          {"write", (bool) c.IsWritable},
          {"notify", (bool) c.IsNotifiable},
          {"indicate", (bool) c.IsIndicatable},
          {"authenticatedSignedWrites", (bool) c.IsSignedWritable},
          {"reliableWrite", false},
          {"writableAuxiliaries", (bool) c.HasExtendedProperties}
        }};
        propsMap.set(id, props);
      }
      cb(seq, JSON::Object::Entries {{"data", JSON::Object::Entries {{"characteristics", arr}, {"propertiesByCharacteristic", propsMap}}}}, oro::runtime::QueuedResponse{});
    }

    void characteristicReadValue(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceUuid, const std::string& charUuid, const oro::runtime::core::Service::Callback cb) override {
      auto it = connections.find(normalizeMac(deviceId));
      if (it == connections.end()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device not connected"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      if (!isLoadedGatt()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotSupportedError"},
          {"message", "Bluetooth GATT API unavailable"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      auto &f = gatt();
      // Find service and characteristic
      USHORT sc = 0;
      f.GetServices(it->second, 0, nullptr, &sc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_SERVICE> svcs;
      svcs.resize(sc);
      if (sc > 0) {
        f.GetServices(it->second, sc, svcs.data(), &sc, BLUETOOTH_GATT_FLAG_NONE);
      }
      for (const auto& [id, child] : includedServices[normalizeMac(deviceId)]) svcs.push_back(child);
      BTH_LE_GATT_SERVICE* target = nullptr;
      for (auto &s : svcs) {
        if (instanceId(s) == serviceUuid) {
          target = &s;
          break;
        }
      }
      if (!target) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Service not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      USHORT cc = 0;
      f.GetCharacteristics(it->second, target, 0, nullptr, &cc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_CHARACTERISTIC> clist;
      clist.resize(cc);
      if (cc > 0) {
        f.GetCharacteristics(it->second, target, cc, clist.data(), &cc, BLUETOOTH_GATT_FLAG_NONE);
      }
      BTH_LE_GATT_CHARACTERISTIC* chr = nullptr;
      for (auto &c : clist) {
        if (instanceId(c) == charUuid) {
          chr = &c;
          break;
        }
      }
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Characteristic not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      USHORT needed = 0;
      HRESULT hr = f.ReadCharacteristicValue(it->second, chr, 0, nullptr, &needed, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_DEVICE);
      if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "Read failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      std::vector<unsigned char> buf;
      buf.resize(needed);
      auto* val = reinterpret_cast<PBTH_LE_GATT_CHARACTERISTIC_VALUE>(buf.data());
      hr = f.ReadCharacteristicValue(it->second, chr, needed, val, &needed, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_DEVICE);
      if (FAILED(hr)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "Read failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      const ULONG n = val->DataSize;
      bytes::Buffer data(n);
      if (n > 0) {
        memcpy(data.data(), val->Data, n);
      }
      http::Headers hdr;
      hdr.set("content-type", "application/octet-stream");
      hdr.set("content-length", (uint64_t) n);
      cb(seq, JSON::Object {}, oro::runtime::QueuedResponse{ oro::runtime::crypto::rand64(), 0, data.shared(), data.size(), hdr.str() });
    }

    void characteristicWriteValue(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceUuid, const std::string& charUuid, const bytes::Buffer& value, bool withoutResponse, const oro::runtime::core::Service::Callback cb) override {
      auto it = connections.find(normalizeMac(deviceId));
      if (it == connections.end()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device not connected"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      if (!isLoadedGatt()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotSupportedError"},
          {"message", "Bluetooth GATT API unavailable"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      auto &f = gatt();
      USHORT sc = 0;
      f.GetServices(it->second, 0, nullptr, &sc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_SERVICE> svcs;
      svcs.resize(sc);
      if (sc > 0) {
        f.GetServices(it->second, sc, svcs.data(), &sc, BLUETOOTH_GATT_FLAG_NONE);
      }
      for (const auto& [id, child] : includedServices[normalizeMac(deviceId)]) svcs.push_back(child);
      BTH_LE_GATT_SERVICE* target = nullptr;
      for (auto &s : svcs) {
        if (instanceId(s) == serviceUuid) {
          target = &s;
          break;
        }
      }
      if (!target) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Service not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      USHORT cc = 0;
      f.GetCharacteristics(it->second, target, 0, nullptr, &cc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_CHARACTERISTIC> clist;
      clist.resize(cc);
      if (cc > 0) {
        f.GetCharacteristics(it->second, target, cc, clist.data(), &cc, BLUETOOTH_GATT_FLAG_NONE);
      }
      BTH_LE_GATT_CHARACTERISTIC* chr = nullptr;
      for (auto &c : clist) {
        if (instanceId(c) == charUuid) {
          chr = &c;
          break;
        }
      }
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Characteristic not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      const size_t n = value.size();
      std::vector<unsigned char> buf;
      buf.resize(sizeof(BTH_LE_GATT_CHARACTERISTIC_VALUE) + n);
      auto* v = reinterpret_cast<PBTH_LE_GATT_CHARACTERISTIC_VALUE>(buf.data());
      memset(v, 0, buf.size());
      v->DataSize = (ULONG) n;
      if (n) {
        memcpy(v->Data, value.data(), n);
      }
      HRESULT hr = f.WriteCharacteristicValue(
        it->second,
        chr,
        v,
        0,
        withoutResponse ? BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE : BLUETOOTH_GATT_FLAG_NONE
      );
      if (FAILED(hr)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "Write failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
    }

    struct NotifyContext { WindowsBackend* self; std::string deviceId; std::string service; std::string characteristic; };
    static VOID WINAPI onGattEvent(BTH_LE_GATT_EVENT_TYPE EventType, PVOID EventOutParameter, PVOID Context) {
      auto* ctx = reinterpret_cast<NotifyContext*>(Context);
      if (!ctx || !ctx->self) return;
      if (EventType != CharacteristicValueChangedEvent) return;
      auto* event = reinterpret_cast<PBLUETOOTH_GATT_VALUE_CHANGED_EVENT>(EventOutParameter);
      if (!event) return;
      auto* cv = event->CharacteristicValue;
      if (!cv) return;
      const ULONG n = cv->DataSize;
      oro::runtime::bytes::Buffer bd(n);
      if (n) memcpy(bd.data(), cv->Data, n);
      ctx->self->svc.notifyCharacteristicValue(ctx->deviceId, ctx->service, ctx->characteristic, bd);
    }
    std::unordered_map<std::string, std::pair<BLUETOOTH_GATT_EVENT_HANDLE, std::unique_ptr<NotifyContext>>> subscriptions;

    void characteristicStartNotifications(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceUuid, const std::string& charUuid, const oro::runtime::core::Service::Callback cb) override {
      auto it = connections.find(normalizeMac(deviceId));
      if (it == connections.end()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Device not connected"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      if (!isLoadedGatt()) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotSupportedError"},
          {"message", "Bluetooth GATT API unavailable"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      auto &f = gatt();
      USHORT sc = 0;
      f.GetServices(it->second, 0, nullptr, &sc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_SERVICE> svcs;
      svcs.resize(sc);
      if (sc > 0) {
        f.GetServices(it->second, sc, svcs.data(), &sc, BLUETOOTH_GATT_FLAG_NONE);
      }
      BTH_LE_GATT_SERVICE* svcPtr = nullptr;
      for (auto &s : svcs) {
        if (instanceId(s) == serviceUuid) {
          svcPtr = &s;
          break;
        }
      }
      if (!svcPtr) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Service not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      USHORT cc = 0;
      f.GetCharacteristics(it->second, svcPtr, 0, nullptr, &cc, BLUETOOTH_GATT_FLAG_NONE);
      std::vector<BTH_LE_GATT_CHARACTERISTIC> clist;
      clist.resize(cc);
      if (cc > 0) {
        f.GetCharacteristics(it->second, svcPtr, cc, clist.data(), &cc, BLUETOOTH_GATT_FLAG_NONE);
      }
      BTH_LE_GATT_CHARACTERISTIC* chr = nullptr;
      for (auto &c : clist) {
        if (instanceId(c) == charUuid) {
          chr = &c;
          break;
        }
      }
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "NotFoundError"},
          {"message", "Characteristic not found"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }

      BLUETOOTH_GATT_VALUE_CHANGED_EVENT_REGISTRATION reg{};
      reg.NumCharacteristics = 1;
      reg.Characteristics[0] = *chr;
      auto ctx = std::make_unique<NotifyContext>();
      ctx->self = this;
      ctx->deviceId = deviceId;
      ctx->service = serviceUuid;
      ctx->characteristic = charUuid;
      BLUETOOTH_GATT_EVENT_HANDLE handle = nullptr;
      HRESULT hr = f.RegisterEvent(it->second, CharacteristicValueChangedEvent, &reg, &onGattEvent, ctx.get(), &handle, BLUETOOTH_GATT_FLAG_NONE);
      if (FAILED(hr)) {
        JSON::Object err = JSON::Object::Entries {{
          {"type", "OperationError"},
          {"message", "RegisterEvent failed"}
        }};
        return cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
      }
      const auto key = subscriptionKey(deviceId, serviceUuid, charUuid);
      const auto existing = subscriptions.find(key);
      if (existing != subscriptions.end()) {
        if (f.UnregisterEvent && existing->second.first) {
          f.UnregisterEvent(existing->second.first, BLUETOOTH_GATT_FLAG_NONE);
        }
        subscriptions.erase(existing);
      }
      subscriptions[key] = { handle, std::move(ctx) };
      cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
    }

    void characteristicStopNotifications(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceUuid, const std::string& charUuid, const oro::runtime::core::Service::Callback cb) override {
      const auto key = subscriptionKey(deviceId, serviceUuid, charUuid);
      auto it = subscriptions.find(key);
      if (it != subscriptions.end()) {
        auto &f = gatt();
        if (f.UnregisterEvent && it->second.first) {
          f.UnregisterEvent(it->second.first, BLUETOOTH_GATT_FLAG_NONE);
        }
        subscriptions.erase(it);
      }
      cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
    }
    void cancelRequest(const std::string& seq, const oro::runtime::core::Service::Callback cb) override {
      cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
      if (choosing && pendingCb) {
        pendingCb(pendingSeq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
        choosing = false;
        pendingSeq.clear();
        pendingCb = nullptr;
        stopDiscoveryTimeout();
        if (watched.empty()) stopWatcher();
      }
    }

    void setAdvertisementWatch (const String& address, bool enable, const Bluetooth::Callback cb) override {
      if (enable) {
        if (FAILED(ensureWatcherStarted())) return cb("", JSON::Object::Entries{{"err", JSON::Object::Entries{
          {"type","InvalidStateError"},{"message","Cannot start Bluetooth advertisement watcher"}
        }}}, {});
        watched.insert(address);
      } else {
        watched.erase(address);
        if (watched.empty() && !choosing) stopWatcher();
      }
      cb("", JSON::Object::Entries{{"data", JSON::Object{}}}, {});
    }

    template <typename T, typename Fetch>
    static HRESULT listGatt (std::vector<T>& values, Fetch fetch) {
      USHORT count = 0;
      HRESULT hr = fetch(0, nullptr, &count);
      if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return S_OK;
      if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) return hr;
      if (!count) return S_OK;
      values.resize(count);
      hr = fetch(count, values.data(), &count);
      if (SUCCEEDED(hr)) values.resize(count);
      return hr;
    }

    void attribute (const String& seq, const Bluetooth::AttributeRequest& req, const Bluetooth::Callback cb) override {
      using Action = Bluetooth::AttributeAction;
      const auto fail = [&](const char* type, const char* message) {
        cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"type",type},{"message",message}}}}, {});
      };
      const auto key = normalizeMac(req.address);
      const auto connection = connections.find(key);
      if (connection == connections.end()) return fail("NetworkError", "Bluetooth device disconnected");
      const auto handle = connection->second;
      const auto& f = gatt();
      if (!f.GetIncludedServices || !f.GetServices || !f.GetDescriptors || !f.GetCharacteristics || !f.ReadDescriptor || !f.WriteDescriptor) {
        return fail("NotSupportedError", "Windows GATT descriptor or included-service API unavailable");
      }
      std::vector<BTH_LE_GATT_SERVICE> primary;
      if (FAILED(listGatt(primary, [&](USHORT size, BTH_LE_GATT_SERVICE* data, USHORT* count) {
        return f.GetServices(handle, size, data, count, BLUETOOTH_GATT_FLAG_NONE);
      }))) return fail("NetworkError", "Service discovery failed");
      const auto top = std::find_if(primary.begin(), primary.end(), [&](const auto& s) { return instanceId(s) == req.service; });
      auto& known = includedServices[key];
      auto service = top != primary.end() ? &*top : known.contains(req.service) ? &known.at(req.service) : nullptr;
      if (!service) return fail("NotFoundError", "Service not found");
      JSON::Array entries;
      if (req.action == Action::IncludedServices) {
        std::vector<BTH_LE_GATT_SERVICE> children;
        if (FAILED(listGatt(children, [&](USHORT size, BTH_LE_GATT_SERVICE* data, USHORT* count) {
          return f.GetIncludedServices(handle, service, size, data, count, BLUETOOTH_GATT_FLAG_NONE);
        }))) return fail("NetworkError", "Included service discovery failed");
        for (const auto& child : children) {
          const auto id = instanceId(child);
          known[id] = child;
          const bool isPrimary = std::any_of(primary.begin(), primary.end(), [&](const auto& s) { return instanceId(s) == id; });
          entries.push(JSON::Object::Entries{{"id", id}, {"primary", isPrimary}});
        }
        return cb(seq, JSON::Object::Entries{{"data", entries}}, {});
      }
      std::vector<BTH_LE_GATT_CHARACTERISTIC> chars;
      if (FAILED(listGatt(chars, [&](USHORT size, BTH_LE_GATT_CHARACTERISTIC* data, USHORT* count) {
        return f.GetCharacteristics(handle, service, size, data, count, BLUETOOTH_GATT_FLAG_NONE);
      }))) return fail("NetworkError", "Characteristic discovery failed");
      const auto ch = std::find_if(chars.begin(), chars.end(), [&](const auto& c) { return instanceId(c) == req.characteristic; });
      if (ch == chars.end()) return fail("NotFoundError", "Characteristic not found");
      std::vector<BTH_LE_GATT_DESCRIPTOR> descriptors;
      if (FAILED(listGatt(descriptors, [&](USHORT size, BTH_LE_GATT_DESCRIPTOR* data, USHORT* count) {
        return f.GetDescriptors(handle, &*ch, size, data, count, BLUETOOTH_GATT_FLAG_NONE);
      }))) return fail("NetworkError", "Descriptor discovery failed");
      for (auto& descriptor : descriptors) {
        const auto id = Bluetooth::attributeId(bthLeUuidToString(descriptor.DescriptorUuid), std::to_string(descriptor.AttributeHandle));
        entries.push(JSON::Object::Entries{{"id", id}});
        if (req.action == Action::Descriptors || id != req.descriptor) continue;
        if (req.action == Action::WriteDescriptor) {
          std::vector<uint8_t> storage(sizeof(BTH_LE_GATT_DESCRIPTOR_VALUE) + req.value.size(), 0);
          auto* v = reinterpret_cast<BTH_LE_GATT_DESCRIPTOR_VALUE*>(storage.data());
          v->DescriptorType = descriptor.DescriptorType;
          v->DescriptorUuid = descriptor.DescriptorUuid;
          v->DataSize = static_cast<ULONG>(req.value.size());
          if (v->DataSize) memcpy(v->Data, req.value.data(), v->DataSize);
          if (FAILED(f.WriteDescriptor(handle, &descriptor, v, BLUETOOTH_GATT_FLAG_NONE))) return fail("NetworkError", "Descriptor write failed");
          return cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
        }
        USHORT size = 0;
        auto hr = f.ReadDescriptor(handle, &descriptor, 0, nullptr, &size, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_DEVICE);
        if ((FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_MORE_DATA)) || size < offsetof(BTH_LE_GATT_DESCRIPTOR_VALUE, Data)) {
          return fail("NetworkError", "Descriptor read failed");
        }
        std::vector<uint8_t> storage(size);
        auto* v = reinterpret_cast<BTH_LE_GATT_DESCRIPTOR_VALUE*>(storage.data());
        if (FAILED(f.ReadDescriptor(handle, &descriptor, size, v, &size, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_DEVICE))) return fail("NetworkError", "Descriptor read failed");
        std::vector<uint8_t> value;
        switch (v->DescriptorType) {
          case CharacteristicExtendedProperties:
            value = {static_cast<uint8_t>(!!v->CharacteristicExtendedProperties.IsReliableWriteEnabled | (!!v->CharacteristicExtendedProperties.IsAuxiliariesWritable << 1)), 0};
            break;
          case ClientCharacteristicConfiguration:
            value = {static_cast<uint8_t>(!!v->ClientCharacteristicConfiguration.IsSubscribeToNotification | (!!v->ClientCharacteristicConfiguration.IsSubscribeToIndication << 1)), 0};
            break;
          case ServerCharacteristicConfiguration:
            value = {static_cast<uint8_t>(!!v->ServerCharacteristicConfiguration.IsBroadcast), 0};
            break;
          case CharacteristicFormat: {
            const auto& format = v->CharacteristicFormat;
            const auto unit = format.Unit.Value.ShortUuid;
            const auto description = format.Description.Value.ShortUuid;
            value = {format.Format, format.Exponent, static_cast<uint8_t>(unit), static_cast<uint8_t>(unit >> 8), format.NameSpace,
              static_cast<uint8_t>(description), static_cast<uint8_t>(description >> 8)};
            break;
          }
          default:
            if (v->DataSize > storage.size() - offsetof(BTH_LE_GATT_DESCRIPTOR_VALUE, Data)) return fail("NetworkError", "Invalid descriptor data length");
            value.assign(v->Data, v->Data + v->DataSize);
        }
        bytes::Buffer bytes(value.size());
        if (!value.empty()) memcpy(bytes.data(), value.data(), value.size());
        http::Headers headers;
        headers.set("content-type", "application/octet-stream");
        headers.set("content-length", static_cast<uint64_t>(value.size()));
        return cb(seq, JSON::Object{}, {oro::runtime::crypto::rand64(), 0, bytes.shared(), bytes.size(), headers.str()});
      }
      if (req.action == Action::Descriptors) return cb(seq, JSON::Object::Entries{{"data", entries}}, {});
      fail("NotFoundError", "Descriptor not found");
    }
  };
}

namespace oro::runtime::core::services {
  std::unique_ptr<Bluetooth::Backend> makeBluetoothBackend(Bluetooth& svc) {
    return std::unique_ptr<Bluetooth::Backend>(new WindowsBackend(svc));
  }
}

#endif // _WIN32
