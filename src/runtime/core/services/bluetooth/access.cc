#include "../bluetooth.hh"
#include "../../../app.hh"
#include "../../../runtime.hh"

namespace oro::runtime::core::services {
  namespace {
    JSON::Object failure (const String& type, const String& message) {
      return JSON::Object::Entries{{"err", JSON::Object::Entries{{"type", type}, {"message", message}}}};
    }

    String opaqueId () {
      Vector<uint8_t> random(16);
      if (uv_random(nullptr, nullptr, random.data(), random.size(), 0, nullptr) != 0) return "";
      return bytes::encodeHexString(random);
    }

    JSON::Object storeAdvertisement (const Bluetooth::Advertisement& packet) {
      JSON::Array services, manufacturer, serviceData;
      for (const auto& uuid : packet.services) {
        if (!Bluetooth::blocked(uuid)) services.push(uuid);
      }
      for (const auto& [uuid, value] : packet.serviceData) {
        if (!Bluetooth::blocked(uuid)) serviceData.push(JSON::Object::Entries{{"uuid", uuid}, {"data", bytes::encodeHexString(value)}});
      }
      for (const auto& [company, value] : packet.manufacturer) {
        if (company == 0x4c && !value.empty() && value.front() == 2) continue;
        manufacturer.push(JSON::Object::Entries{{"company", company}, {"data", bytes::encodeHexString(value)}});
      }
      return JSON::Object::Entries{{"services", services}, {"manufacturer", manufacturer}, {"serviceData", serviceData}};
    }

    Bluetooth::Advertisement loadAdvertisement (const JSON::Object& object) {
      Bluetooth::Advertisement packet;
      for (const auto& uuid : object.get("services").as<JSON::Array>()) {
        packet.services.push_back(uuid.as<JSON::String>().value());
      }
      for (const auto* field : {"manufacturer", "serviceData"}) {
        for (const auto& item : object.get(field).as<JSON::Array>()) {
          const auto& entry = item.as<JSON::Object>();
          const auto data = bytes::decodeHexString(entry.get("data").as<JSON::String>().value());
          Vector<uint8_t> value(data.begin(), data.end());
          if (entry.has("company")) {
            packet.manufacturer.emplace(entry.get("company").as<JSON::Number>().value(), std::move(value));
          } else {
            packet.serviceData.emplace(entry.get("uuid").as<JSON::String>().value(), std::move(value));
          }
        }
      }
      return packet;
    }

    JSON::Object deviceInfo (const Bluetooth::Grant& grant) {
      return JSON::Object::Entries{{"id", grant.id}, {"name", grant.name}};
    }
  }

  String Bluetooth::grantStorageScope (const String& origin) {
    // Existing application grants use a portless DNS host. StateManager
    // normalizes scopes to scheme and hostname, so preserve other authorities
    // in a single, reversible host label before passing them to storage.
    const auto schemeEnd = origin.find("://");
    if (schemeEnd == String::npos || origin.empty()) return "";
    if (origin.find(':', schemeEnd + 3) != String::npos) {
      return "webbluetooth-authority://" + bytes::encodeHexString(origin);
    }
    return "webbluetooth-" + origin;
  }

  bool Bluetooth::blocked (const String& uuid, bool writing) {
    // WebBluetoothCG/registries, gatt_blocklist.txt
    static const std::set<String> excluded{
      normalizeUUID("1812"), "00001530-1212-efde-1523-785feabcd123",
      "f000ffc0-0451-4000-b000-000000000000", normalizeUUID("00060000"),
      normalizeUUID("fffd"), normalizeUUID("fff9"), normalizeUUID("fde2"),
      normalizeUUID("2a03"), normalizeUUID("2a25")
    };
    const auto canonical = normalizeUUID(uuid);
    return excluded.contains(canonical) || (writing &&
      (canonical == normalizeUUID("2a02") || canonical == normalizeUUID("2902") || canonical == normalizeUUID("2903")));
  }

  bool Bluetooth::loadGrants (const String& origin) {
    if (origin.empty()) return false;
    if (grants.contains(origin)) return true;
    auto& state = services.state;
    if (!state.isReady()) return false;
    Map<String, StoredGrant> loaded;
    const auto scope = grantStorageScope(origin);
    for (const auto& id : state.listKeys(scope)) {
      const auto stored = state.getString(scope, id);
      if (!stored) continue;
      try {
        const auto object = JSON::parse(*stored).as<JSON::Object>();
        StoredGrant grant{{id, object.get("address").as<JSON::String>().value(), object.get("name").as<JSON::String>().value(), {}}, {}, {}, {}};
        if (object.get("advertisement").isObject()) {
          grant.advertisement = loadAdvertisement(object.get("advertisement").as<JSON::Object>());
        }
        for (const auto& uuid : object.get("services").as<JSON::Array>()) {
          grant.services.insert(uuid.as<JSON::String>().value());
        }
        if (object.get("manufacturers").isArray()) {
          for (const auto& company : object.get("manufacturers").as<JSON::Array>()) {
            grant.manufacturers.insert(company.as<JSON::Number>().value());
          }
        }
        loaded.emplace(id, std::move(grant));
      } catch (...) {
        return false;
      }
    }
    grants.emplace(origin, std::move(loaded));
    return true;
  }

  bool Bluetooth::saveGrant (const Client& client, const Candidate& candidate, const std::set<String>& allowed, const std::set<uint16_t>& companies, Grant& result) {
    Lock lock(accessMutex);
    if (!loadGrants(client.origin)) return false;
    auto& devices = grants.at(client.origin);
    const auto packet = storeAdvertisement(candidate.advertisement);
    StoredGrant record{{candidate.id, candidate.address, candidate.advertisement.name, allowed}, loadAdvertisement(packet), companies, {}};
    for (const auto& [id, previous] : devices) {
      if (previous.address == candidate.address) {
        record.id = id;
        record.watchers = previous.watchers;
        record.manufacturers.insert(previous.manufacturers.begin(), previous.manufacturers.end());
        record.services.insert(previous.services.begin(), previous.services.end());
        break;
      }
    }
    JSON::Array uuids, manufacturers;
    for (auto company : record.manufacturers) manufacturers.push(company);
    for (const auto& uuid : record.services) uuids.push(uuid);
    const JSON::Object stored = JSON::Object::Entries{
      {"address", record.address}, {"name", record.name}, {"services", uuids}, {"manufacturers", manufacturers}, {"advertisement", packet}
    };
    if (!services.state.putString(grantStorageScope(client.origin), record.id, stored.str())) return false;
    result = record;
    devices.insert_or_assign(record.id, std::move(record));
    return true;
  }

  JSON::Array Bluetooth::grantedDevices (const Client& client, const ParsedRequestDeviceOptions* options, const std::optional<String>& deviceId) {
    Lock lock(accessMutex);
    JSON::Array result;
    if (loadGrants(client.origin)) {
      for (const auto& [id, grant] : grants.at(client.origin)) {
        if (deviceId && *deviceId != id) continue;
        const auto& packet = grant.advertisement;
        if (options && !anyFilterMatches(*options, grant.name, packet.services, packet.manufacturer, packet.serviceData)) continue;
        result.push(deviceInfo(grant));
      }
    }
    return result;
  }

  std::optional<Bluetooth::Grant> Bluetooth::getGrant (const Client& client, const String& id) {
    Lock lock(accessMutex);
    if (loadGrants(client.origin)) {
      const auto& devices = grants.at(client.origin);
      if (devices.contains(id)) return devices.at(id);
    }
    return {};
  }

  bool Bluetooth::forget (const Client& client, const String& id) {
    Lock lock(accessMutex);
    if (!loadGrants(client.origin)) return false;
    auto& devices = grants.at(client.origin);
    if (!devices.contains(id)) return true;
    if (!services.state.remove(grantStorageScope(client.origin), id)) return false;
    const auto& grant = devices.at(id);
    for (const auto& [doc, watcher] : grant.watchers) emitEvent({watcher.client, grant}, "bluetooth.watchended", {});
    devices.erase(id);
    return true;
  }

  void Bluetooth::requestDevice (const Client& client, const String& seq, const JSON::Any& options, Callback cb) {
    ParsedRequestDeviceOptions parsed;
    JSON::Object err;
    if (!parseRequestDeviceOptions(options, parsed, &err)) {
      return cb(seq, JSON::Object::Entries{{"err", err}}, {});
    }
    Scan scan{client, seq, opaqueId(), options, cb, {}, {}};
    if (scan.key.empty()) return cb(seq, failure("OperationError", "Could not create a chooser"), {});
    for (const auto& filter : parsed.filters) {
      for (const auto& uuid : filter.services) {
        if (blocked(uuid)) return cb(seq, failure("SecurityError", "Restricted Bluetooth service"), {});
        scan.services.insert(uuid);
      }
    }
    for (const auto& uuid : parsed.optionalServices) {
      if (!blocked(uuid)) scan.services.insert(uuid);
    }
    {
      Lock lock(accessMutex);
      if (waiting.size() >= 32) return cb(seq, failure("InvalidStateError", "Bluetooth chooser queue is full"), {});
      waiting.push_back(std::move(scan));
    }
    loop.dispatch([this] { nextScan(); });
  }

  void Bluetooth::chooserStarted (const String& sequence) {
    services.timers.setTimeout(4000, [this, sequence] { presentChooser(sequence); });
  }

  void Bluetooth::discovered (const String& sequence, const Advertisement& packet) {
    if (packet.address.empty()) return;
    Lock lock(accessMutex);
    if (!activeScan || activeScan->key != sequence || activeScan->presenting) return;
    auto& candidates = activeScan->candidates;
    if (candidates.contains(packet.address)) {
      candidates.at(packet.address).advertisement = packet;
      return;
    }
    if (candidates.size() >= 256) return;
    const auto id = opaqueId();
    if (id.empty()) return;
    candidates.emplace(packet.address, Candidate{id, packet.address, packet});
    if (candidates.size() == 1) {
      services.timers.setTimeout(1500, [this, sequence] { presentChooser(sequence); });
    }
  }

  void Bluetooth::finishScan (const String& key, const JSON::Any& result) {
    {
      Lock lock(accessMutex);
      if (!activeScan || activeScan->key != key || activeScan->presenting) return;
      if (activeScan->candidates.empty()) return settleScan(key, result);
    }
    presentChooser(key);
  }

  void Bluetooth::presentChooser (const String& key) {
    Client client;
    Vector<Candidate> choices;
    std::set<String> allowed;
    ParsedRequestDeviceOptions options;
    {
      Lock lock(accessMutex);
      if (!activeScan || activeScan->key != key || activeScan->presenting) return;
      activeScan->presenting = true;
      client = activeScan->client;
      allowed = activeScan->services;
      parseRequestDeviceOptions(activeScan->options, options);
      for (const auto& [address, candidate] : activeScan->candidates) choices.push_back(candidate);
    }
    // Once the list is shown, the user's decision has no radio scan deadline.
    cancelRequest(key, [](auto, auto, auto) {});
    dispatcher.dispatch([this, key, client, choices, allowed, companies = options.optionalManufacturers] {
      const auto window = context.getRuntime()->windowManager.getWindow(client.window);
      if (!window || !window->bridge || window->bridge->hardwareOrigin(client.document) != client.origin) {
        return settleScan(key, failure("AbortError", "Requesting document changed"));
      }
      Vector<String> labels;
      for (const auto& candidate : choices) {
        labels.push_back(candidate.advertisement.name.empty() ? "Unnamed Bluetooth device" : candidate.advertisement.name);
      }
      labels.push_back(choices.empty() ? "No devices found — search again" : "Search again");
      window->dialog.chooseBluetooth(client.origin, labels, [this, key, client, choices, allowed, companies](int index) {
        loop.dispatch([this, key, client, choices, allowed, companies, index] {
          {
            Lock lock(accessMutex);
            if (!activeScan || activeScan->key != key) return;
          }
          auto* runtime = context.getRuntime();
          const auto window = runtime->windowManager.getWindow(client.window);
          if (index < 0 || static_cast<size_t>(index) > choices.size() || !runtime->hasPermission("bluetooth") ||
              !window || !window->bridge || window->bridge->hardwareOrigin(client.document) != client.origin) {
            return settleScan(key, failure("NotFoundError", "Bluetooth selection cancelled"));
          }
          if (static_cast<size_t>(index) == choices.size()) {
            const auto fresh = opaqueId();
            if (fresh.empty()) return settleScan(key, failure("OperationError", "Could not restart discovery"));
            {
              Lock lock(accessMutex);
              if (!activeScan || activeScan->key != key) return;
              activeScan->key = fresh;
              activeScan->candidates.clear();
              activeScan->presenting = false;
              waiting.push_front(std::move(*activeScan));
              activeScan.reset();
            }
            return nextScan();
          }
          Grant grant;
          if (!saveGrant(client, choices[index], allowed, companies, grant)) {
            return settleScan(key, failure("OperationError", "Could not save Bluetooth permission"));
          }
          settleScan(key, JSON::Object::Entries{{"data", JSON::Object::Entries{{"device", deviceInfo(grant)}}}});
        });
      });
    });
  }

  void Bluetooth::settleScan (const String& key, const JSON::Any& result) {
    std::optional<Scan> finished;
    {
      Lock lock(accessMutex);
      if (!activeScan || activeScan->key != key) return;
      finished = std::move(activeScan);
      activeScan.reset();
    }
    finished->callback(finished->seq, result, {});
    loop.dispatch([this] { nextScan(); });
  }

  void Bluetooth::disconnectClient (uint64_t document) {
    removeAvailabilityObserver(document);
    loop.dispatch([this, document] {
      Vector<Scan> cancelled;
      Vector<String> stopped;
      String key;
      {
        Lock lock(accessMutex);
        for (auto& [origin, devices] : grants) {
          for (auto& [id, grant] : devices) {
            if (grant.watchers.erase(document)) stopped.push_back(grant.address);
          }
        }
        for (auto it = waiting.begin(); it != waiting.end();) {
          if (it->client.document == document) {
            cancelled.push_back(std::move(*it));
            it = waiting.erase(it);
          } else {
            ++it;
          }
        }
        if (activeScan && activeScan->client.document == document) key = activeScan->key;
      }
      for (const auto& address : stopped) stopUnusedWatch(address);
      Vector<Connection> released;
      for (const auto& [address, clients] : connections) {
        if (clients.contains(document)) released.push_back(clients.at(document));
      }
      for (const auto& connection : released) {
        disconnect(connection.client, connection.grant, [](auto, auto, auto) {});
      }
      const auto reason = failure("AbortError", "Requesting document changed");
      for (auto& scan : cancelled) scan.callback(scan.seq, reason, {});
      if (!key.empty()) {
        cancelRequest(key, [](auto, auto, auto) {});
        settleScan(key, reason);
      }
    });
  }
}
