#include <cstdio>

#include "../../debug.hh"
#include "../../runtime.hh"
#include "../services.hh"
#include "../../string.hh"
#include "bluetooth.hh"

namespace oro::runtime::core::services {
  using oro::runtime::string::toLowerCase;

  std::unique_ptr<Bluetooth::Backend> makeBluetoothBackend (Bluetooth&);

  static Bluetooth::Backend* ensureBackend (Bluetooth* svc) {
#if ORO_RUNTIME_PLATFORM_APPLE || ORO_RUNTIME_PLATFORM_WINDOWS || ORO_RUNTIME_PLATFORM_LINUX || ORO_RUNTIME_PLATFORM_ANDROID
    if (!svc->backend) svc->backend = makeBluetoothBackend(*svc);
#endif
    return svc->backend.get();
  }

  // Helper to reply NotSupported
  static inline JSON::Object NotSupported (const String& message = "Bluetooth is not supported on this platform") {
    return JSON::Object::Entries {
      {"err", JSON::Object::Entries {
        {"type", "NotSupportedError"},
        {"message", message}
      }}
    };
  }

  String Bluetooth::normalizeUUID (const String& uuid) {
    const auto lower = toLowerCase(uuid);
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    if ((lower.size() == 4 || lower.size() == 8) && std::all_of(lower.begin(), lower.end(), hex)) {
      return String(8 - lower.size(), '0') + lower + "-0000-1000-8000-00805f9b34fb";
    }
    if (lower.size() != 36) return "";
    for (size_t i = 0; i < lower.size(); ++i) {
      const bool hyphen = i == 8 || i == 13 || i == 18 || i == 23;
      if (hyphen ? lower[i] != '-' : !hex(lower[i])) return "";
    }
    return lower;
  }

  String Bluetooth::attributeId (const String& uuid, const String& instance) {
    return normalizeUUID(uuid) + "#" + instance;
  }

  String Bluetooth::attributeUUID (const String& id) {
    return normalizeUUID(id.substr(0, id.find('#')));
  }

  static unsigned integer (const JSON::Any& value, unsigned maximum) {
    if (!value.isNumber()) throw std::invalid_argument("Expected an unsigned integer");
    const auto n = value.as<JSON::Number>().value();
    if (!(n >= 0 && n <= maximum) || n != static_cast<unsigned>(n)) throw std::invalid_argument("Integer outside supported range");
    return static_cast<unsigned>(n);
  }

  static String uuidValue (const JSON::Any& value) {
    if (value.isNumber()) {
      char text[9];
      snprintf(text, sizeof(text), "%08x", integer(value, UINT32_MAX));
      return Bluetooth::normalizeUUID(text);
    }
    const auto uuid = value.isString() ? Bluetooth::normalizeUUID(value.as<JSON::String>().value()) : "";
    if (uuid.empty()) throw std::invalid_argument("Invalid Bluetooth UUID");
    return uuid;
  }

  static const JSON::Array& array (const JSON::Any& value, bool allowEmpty = false) {
    if (!value.isArray() || (!allowEmpty && !value.as<JSON::Array>().size())) throw std::invalid_argument("Expected a non-empty array");
    return value.as<JSON::Array>();
  }

  static Bluetooth::DataPattern dataPattern (const JSON::Object& object) {
    Bluetooth::DataPattern pattern;
    if (object.has("dataPrefix")) {
      for (const auto& byte : array(object.get("dataPrefix"))) pattern.prefix.push_back(integer(byte, 255));
    }
    const auto key = object.has("mask") ? "mask" : "dataMask";
    if (object.has(key)) {
      for (const auto& byte : array(object.get(key))) pattern.mask.push_back(integer(byte, 255));
      if (pattern.mask.size() != pattern.prefix.size()) throw std::invalid_argument("mask length must match dataPrefix");
    } else {
      pattern.mask.assign(pattern.prefix.size(), 255);
    }
    return pattern;
  }

  static Bluetooth::DeviceFilter parseFilter (const JSON::Any& entry) {
    if (!entry.isObject()) throw std::invalid_argument("Expected a Bluetooth device filter");
    const auto& object = entry.as<JSON::Object>();
    Bluetooth::DeviceFilter filter;
    if (object.has("services")) {
      for (const auto& value : array(object.get("services"))) filter.services.push_back(uuidValue(value));
    }
    for (const auto key : {"name", "namePrefix"}) {
      if (!object.has(key)) continue;
      if (!object.get(key).isString()) throw std::invalid_argument("Bluetooth name must be a string");
      const auto name = object.get(key).as<JSON::String>().value();
      if (name.size() > 248) throw std::invalid_argument("Bluetooth name is too long");
      if (String(key) == "name") {
        filter.hasName = true;
        filter.name = name;
      } else {
        if (name.empty()) throw std::invalid_argument("namePrefix must be non-empty");
        filter.hasNamePrefix = true;
        filter.namePrefix = name;
      }
    }
    if (object.has("manufacturerData")) {
      for (const auto& entry : array(object.get("manufacturerData"))) {
        if (!entry.isObject()) throw std::invalid_argument("Invalid manufacturer data filter");
        const auto& data = entry.as<JSON::Object>();
        const auto company = integer(data.get("companyIdentifier"), 65535);
        auto pattern = dataPattern(data);
        if (company == 0x4c && !pattern.prefix.empty() && pattern.mask.front() == 255 && pattern.prefix.front() == 2) {
          throw std::domain_error("Restricted manufacturer data");
        }
        if (!filter.manufacturerData.emplace(company, std::move(pattern)).second) throw std::invalid_argument("Duplicate company identifier");
      }
    }
    if (object.has("serviceData")) {
      for (const auto& entry : array(object.get("serviceData"))) {
        if (!entry.isObject()) throw std::invalid_argument("Invalid service data filter");
        const auto& data = entry.as<JSON::Object>();
        if (!filter.serviceData.emplace(uuidValue(data.get("service")), dataPattern(data)).second) {
          throw std::invalid_argument("Duplicate service data UUID");
        }
      }
    }
    if (filter.services.empty() && !filter.hasName && !filter.hasNamePrefix && filter.manufacturerData.empty() && filter.serviceData.empty()) {
      throw std::invalid_argument("Empty Bluetooth filter");
    }
    return filter;
  }

  bool Bluetooth::parseRequestDeviceOptions (const JSON::Any& input, ParsedRequestDeviceOptions& out,
    JSON::Object* error, ParsedRequestDeviceOptions::ServiceMatchMode mode) {
    try {
      if (!input.isObject()) throw std::invalid_argument("Expected Bluetooth request options");
      const auto& options = input.as<JSON::Object>();
      out = {};
      out.servicesMatch = mode;
      if (options.has("optionalManufacturerData")) {
        for (const auto& value : array(options.get("optionalManufacturerData"), true)) {
          out.optionalManufacturers.insert(integer(value, 65535));
        }
      }
      out.acceptAllDevices = options.get("acceptAllDevices").isBoolean() && options.get("acceptAllDevices").as<JSON::Boolean>().value();
      if (out.acceptAllDevices == options.has("filters") || (out.acceptAllDevices && options.has("exclusionFilters"))) {
        throw std::invalid_argument("Choose either filters or acceptAllDevices");
      }
      if (options.has("filters")) {
        for (const auto& entry : array(options.get("filters"))) out.filters.push_back(parseFilter(entry));
      }
      if (options.has("exclusionFilters")) {
        for (const auto& entry : array(options.get("exclusionFilters"))) out.exclusions.push_back(parseFilter(entry));
      }
      if (options.has("optionalServices")) {
        for (const auto& entry : array(options.get("optionalServices"), true)) out.optionalServices.push_back(uuidValue(entry));
      }
      if (options.has("timeoutMs")) out.timeoutMs = integer(options.get("timeoutMs"), INT32_MAX);
      if (options.has("servicesMatch")) {
        const auto& value = options.get("servicesMatch");
        const auto match = value.isString() ? value.as<JSON::String>().value() : "";
        if (match != "any" && match != "all") throw std::invalid_argument("Invalid servicesMatch");
        out.servicesMatch = match == "any" ? ParsedRequestDeviceOptions::ServiceMatchMode::Any : ParsedRequestDeviceOptions::ServiceMatchMode::All;
      }
      return true;
    } catch (const std::domain_error& e) {
      if (error) *error = JSON::Object::Entries{{"type", "SecurityError"}, {"message", e.what()}};
    } catch (const std::exception& e) {
      if (error) *error = JSON::Object::Entries{{"type", "TypeError"}, {"message", e.what()}};
    }
    return false;
  }

  template<class Key>
  static bool matchData (const Map<Key, Bluetooth::DataPattern>& required, const Map<Key, Vector<uint8_t>>& advertised) {
    for (const auto& [key, pattern] : required) {
      const auto it = advertised.find(key);
      if (it == advertised.end() || it->second.size() < pattern.prefix.size()) return false;
      for (size_t i = 0; i < pattern.prefix.size(); ++i) {
        if (((it->second[i] ^ pattern.prefix[i]) & pattern.mask[i]) != 0) return false;
      }
    }
    return true;
  }

  bool Bluetooth::filterMatches (const DeviceFilter& filter, const String& name, const Vector<String>& services,
    const Map<uint16_t, Vector<uint8_t>>& manufacturer, ParsedRequestDeviceOptions::ServiceMatchMode mode,
    const Map<String, Vector<uint8_t>>& serviceData) {
    if ((filter.hasName && filter.name != name) || (filter.hasNamePrefix && !name.starts_with(filter.namePrefix))) return false;
    const auto hasService = [&](const String& uuid) { return std::find(services.begin(), services.end(), uuid) != services.end(); };
    const bool servicesMatch = filter.services.empty() || (mode == ParsedRequestDeviceOptions::ServiceMatchMode::Any
      ? std::any_of(filter.services.begin(), filter.services.end(), hasService)
      : std::all_of(filter.services.begin(), filter.services.end(), hasService));
    return servicesMatch && matchData(filter.manufacturerData, manufacturer) && matchData(filter.serviceData, serviceData);
  }

  bool Bluetooth::anyFilterMatches (const ParsedRequestDeviceOptions& options, const String& name, const Vector<String>& services,
    const Map<uint16_t, Vector<uint8_t>>& manufacturer, const Map<String, Vector<uint8_t>>& serviceData) {
    const auto matches = [&](const DeviceFilter& filter) {
      return filterMatches(filter, name, services, manufacturer, options.servicesMatch, serviceData);
    };
    return (options.acceptAllDevices || std::any_of(options.filters.begin(), options.filters.end(), matches)) &&
      std::none_of(options.exclusions.begin(), options.exclusions.end(), matches);
  }

  void Bluetooth::dispatchBackend (Function<void()> work) {
#if ORO_RUNTIME_PLATFORM_LINUX && !ORO_RUNTIME_PLATFORM_ANDROID
    queue.push(work);
#elif ORO_RUNTIME_PLATFORM_APPLE
    dispatcher.dispatch(work);
#else
    loop.dispatch(work);
#endif
  }

  void Bluetooth::getAvailability (const String& seq, const Callback cb) {
    dispatchBackend([=, this]() {
      if (enabled) {
        if (auto* platform = ensureBackend(this)) return platform->getAvailability(seq, cb);
      }
      cb(seq, JSON::Object::Entries{{"data", JSON::Object::Entries{{"available", false}}}}, {});
    });
  }

  void Bluetooth::Backend::reportAvailability (Bluetooth& service, bool available) {
    Vector<AvailabilityObserver> listeners;
    {
      Lock lock(availabilityMutex);
      for (const auto& entry : availabilityObservers) listeners.push_back(entry.second);
    }
    for (const auto& observer : listeners) {
      service.dispatcher.dispatch([&service, observer, available] {
        auto* runtime = service.context.getRuntime();
        const auto window = runtime->windowManager.getWindow(observer.client.window);
        if (!window || !window->bridge || !runtime->hasPermission("bluetooth")) return;
        window->bridge->emitToDocument(observer.client.document, "bluetooth.availability", JSON::Object::Entries{
          {"observer", observer.id}, {"available", available}
        });
      });
    }
  }

  void Bluetooth::observeAvailability (const Client& client, const String& id, bool observe, Callback cb) {
    dispatchBackend([=, this] {
      auto* platform = observe && enabled ? ensureBackend(this) : backend.get();
      bool supported = false;
      if (platform) {
        Lock lock(platform->availabilityMutex);
        auto& observers = platform->availabilityObservers;
        if (observe) {
          supported = !observers.empty() || platform->setAvailabilityEventsEnabled(true);
          if (supported) observers.insert_or_assign(client.document, Backend::AvailabilityObserver{client, id});
        } else if (auto it = observers.find(client.document); it != observers.end() && it->second.id == id) {
          observers.erase(it);
          if (observers.empty()) platform->setAvailabilityEventsEnabled(false);
        }
      }
      cb("", JSON::Object::Entries{{"data", JSON::Object::Entries{{"notifications", supported}}}}, {});
    });
  }

  void Bluetooth::removeAvailabilityObserver (uint64_t document) {
    dispatchBackend([this, document] {
      if (!backend) return;
      Lock lock(backend->availabilityMutex);
      if (backend->availabilityObservers.erase(document) && backend->availabilityObservers.empty()) {
        backend->setAvailabilityEventsEnabled(false);
      }
    });
  }

  void Bluetooth::nextScan () {
    Scan scan;
    {
      Lock lock(accessMutex);
      if (activeScan || waiting.empty()) return;
      activeScan = std::move(waiting.front());
      waiting.pop_front();
      scan = *activeScan;
    }
    auto* runtime = context.getRuntime();
    const auto window = runtime->windowManager.getWindow(scan.client.window);
    if (!runtime->hasPermission("bluetooth") || !window || !window->bridge ||
        window->bridge->hardwareOrigin(scan.client.document) != scan.client.origin) {
      return settleScan(scan.key, JSON::Object::Entries{{"err", JSON::Object::Entries{
        {"type", "AbortError"}, {"message", "Requesting document changed"}
      }}});
    }
    dispatchBackend([this, scan] {
      if (enabled) {
        if (auto* be = ensureBackend(this)) {
          return be->requestDevice(scan.key, scan.options, [this, key = scan.key](auto, auto result, auto) {
            loop.dispatch([this, key, result] { finishScan(key, result); });
          });
        }
      }
      loop.dispatch([this, key = scan.key] { settleScan(key, NotSupported()); });
    });
  }

  void Bluetooth::gattConnect (const String& seq, const DeviceID& deviceId, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->gattConnect(seq, deviceId, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::gattDisconnect (const String& seq, const DeviceID& deviceId, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->gattDisconnect(seq, deviceId, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::gattGetPrimaryServices (const String& seq, const DeviceID& deviceId, const String& service, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->gattGetPrimaryServices(seq, deviceId, service, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::serviceGetCharacteristics (const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->serviceGetCharacteristics(seq, deviceId, service, characteristic, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::characteristicReadValue (const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->characteristicReadValue(seq, deviceId, service, characteristic, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::characteristicWriteValue (const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const bytes::Buffer& value, bool withoutResponse, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->characteristicWriteValue(seq, deviceId, service, characteristic, value, withoutResponse, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::characteristicStartNotifications (const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->characteristicStartNotifications(seq, deviceId, service, characteristic, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::characteristicStopNotifications (const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->characteristicStopNotifications(seq, deviceId, service, characteristic, cb);
      cb(seq, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::cancelRequest (const String& seq, const Callback cb) {
    dispatchBackend([=, this]() {
      if (auto* be = ensureBackend(this)) return be->cancelRequest(seq, cb);
      cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, QueuedResponse{});
    });
  }

  void Bluetooth::attribute (const String& seq, const AttributeRequest& request, Callback cb) {
    dispatchBackend([=, this] {
      if (auto* be = ensureBackend(this)) return be->attribute(seq, request, cb);
      cb(seq, NotSupported(), {});
    });
  }

  void Bluetooth::watch (const Client& client, const Grant& grant, bool enable, Callback cb) {
    const auto token = crypto::rand64();
    {
      Lock lock(accessMutex);
      auto& subscribers = grants.at(client.origin).at(grant.id).watchers;
      if (enable) subscribers[client.document] = {client, token};
      else subscribers.erase(client.document);
    }
    if (!enable) {
      stopUnusedWatch(grant.address);
      return cb("", JSON::Object::Entries{{"data", JSON::Object{}}}, {});
    }
    dispatchBackend([=, this] {
      auto done = [=, this](auto seq, JSON::Any result, auto body) {
        loop.dispatch([=, this] {
          if (result.isObject() && result.as<JSON::Object>().has("err")) {
            Lock lock(accessMutex);
            auto& devices = grants.at(client.origin);
            if (devices.contains(grant.id)) {
              auto& watchers = devices.at(grant.id).watchers;
              auto it = watchers.find(client.document);
              if (it != watchers.end() && it->second.token == token) watchers.erase(it);
            }
          }
          cb(seq, result, body);
        });
      };
      if (auto* be = ensureBackend(this)) return be->setAdvertisementWatch(grant.address, true, done);
      done(String{}, NotSupported(), QueuedResponse{});
    });
  }

  void Bluetooth::stopUnusedWatch (const String& address) {
    {
      Lock lock(accessMutex);
      for (const auto& [origin, devices] : grants) {
        for (const auto& [id, grant] : devices) {
          if (grant.address == address && !grant.watchers.empty()) return;
        }
      }
    }
    dispatchBackend([this, address] {
      if (backend) backend->setAdvertisementWatch(address, false, [](auto, auto, auto) {});
    });
  }

  void Bluetooth::watchEnded (const String& address) {
    loop.dispatch([this, address] {
      Lock lock(accessMutex);
      for (auto& [origin, devices] : grants) {
        for (auto& [id, grant] : devices) {
          if (grant.address != address) continue;
          for (const auto& [document, watch] : grant.watchers) emitEvent({watch.client, grant}, "bluetooth.watchended", {});
          grant.watchers.clear();
        }
      }
    });
  }

  void Bluetooth::advertisement (const Advertisement& adv) {
    loop.dispatch([this, adv] {
      Lock lock(accessMutex);
      for (const auto& [origin, devices] : grants) {
        for (const auto& [id, grant] : devices) {
          if (grant.address != adv.address || grant.watchers.empty()) continue;
          JSON::Array uuids, manufacturer, data;
          for (const auto& uuid : adv.services) {
            if (grant.services.contains(uuid) && !blocked(uuid)) uuids.push(uuid);
          }
          for (const auto& [uuid, value] : adv.serviceData) {
            if (grant.services.contains(uuid) && !blocked(uuid)) {
              data.push(JSON::Object::Entries{{"uuid", uuid}, {"data", bytes::encodeHexString(value)}});
            }
          }
          for (const auto& [company, value] : adv.manufacturer) {
            if (grant.manufacturers.contains(company) && !(company == 0x4c && !value.empty() && value[0] == 2)) {
              manufacturer.push(JSON::Object::Entries{{"company", company}, {"data", bytes::encodeHexString(value)}});
            }
          }
          JSON::Object detail = JSON::Object::Entries{{"services", uuids}, {"serviceData", data}, {"manufacturerData", manufacturer}};
          if (!adv.name.empty()) detail.set("name", adv.name);
          if (adv.rssi) detail.set("rssi", *adv.rssi);
          if (adv.txPower) detail.set("txPower", *adv.txPower);
          if (adv.appearance) detail.set("appearance", *adv.appearance);
          for (const auto& [document, watch] : grant.watchers) emitEvent({watch.client, grant}, "bluetooth.advertisementreceived", detail);
        }
      }
    });
  }
}
