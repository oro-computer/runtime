#if defined(__linux__) && !defined(__ANDROID__)
#include "../../../debug.hh"
#include "../bluetooth.hh"
#include "../../../app.hh"
#include "../../../string.hh"
#include <dbus/dbus.h>
#include <gio/gio.h>
#include <cstring>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <utility>
#include <cmath>
#include <mutex>
#include <memory>
#include <atomic>

using oro::runtime::String;
using oro::runtime::Vector;
using oro::runtime::Map;
using oro::runtime::core::services::Bluetooth;
namespace JSON = oro::runtime::JSON;

namespace {
  static inline JSON::Object makeError(const char* type, const char* message) {
    return JSON::Object::Entries {
      {"err", JSON::Object::Entries {
        {"type", type},
        {"message", message}
      }}
    };
  }

  std::once_flag g_dbusThreadsInitFlag;

  class LinuxBackend final : public Bluetooth::Backend {
    Bluetooth& svc;
    bool choosing = false;
    std::set<String> watched;
    oro::runtime::String pendingSeq;
    oro::runtime::core::Service::Callback pendingCb = nullptr;
    DBusConnection* conn = nullptr;
    DBusConnection* signals = nullptr;
    std::atomic<bool> pumping{false};
    std::thread pump;
    std::string adapterPath;
    Map<String, bool> adapterPower;

    static bool anyPowered (const Map<String, bool>& adapters) {
      return std::any_of(adapters.begin(), adapters.end(), [](const auto& item) { return item.second; });
    }

    static std::optional<bool> poweredProperty (DBusMessageIter properties) {
      DBusMessageIter entries;
      dbus_message_iter_recurse(&properties, &entries);
      while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter pair;
        dbus_message_iter_recurse(&entries, &pair);
        const char* name = nullptr;
        dbus_message_iter_get_basic(&pair, &name);
        dbus_message_iter_next(&pair);
        if (strcmp(name, "Powered") == 0) {
          DBusMessageIter value;
          dbus_message_iter_recurse(&pair, &value);
          if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t powered;
            dbus_message_iter_get_basic(&value, &powered);
            return powered != 0;
          }
        }
        dbus_message_iter_next(&entries);
      }
      return {};
    }

    static void readAdapter (Map<String, bool>& adapters, const char* path, DBusMessageIter interfaces) {
      DBusMessageIter entries;
      dbus_message_iter_recurse(&interfaces, &entries);
      while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter pair;
        dbus_message_iter_recurse(&entries, &pair);
        const char* name = nullptr;
        dbus_message_iter_get_basic(&pair, &name);
        if (strcmp(name, "org.bluez.Adapter1") == 0 && dbus_message_iter_next(&pair)) {
          adapters[path] = poweredProperty(pair).value_or(false);
          return;
        }
        dbus_message_iter_next(&entries);
      }
    }

    static Map<String, bool> readAdapters () {
      Map<String, bool> adapters;
      auto* bus = dbus_bus_get(DBUS_BUS_SYSTEM, nullptr);
      if (!bus) return adapters;
      auto* request = dbus_message_new_method_call("org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
      if (request) {
        dbus_message_set_auto_start(request, FALSE);
        auto* reply = dbus_connection_send_with_reply_and_block(bus, request, 1200, nullptr);
        dbus_message_unref(request);
        if (reply) {
          DBusMessageIter root;
          if (dbus_message_has_signature(reply, "a{oa{sa{sv}}}") && dbus_message_iter_init(reply, &root)) {
            DBusMessageIter objects;
            dbus_message_iter_recurse(&root, &objects);
            while (dbus_message_iter_get_arg_type(&objects) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter entry;
              dbus_message_iter_recurse(&objects, &entry);
              const char* path = nullptr;
              dbus_message_iter_get_basic(&entry, &path);
              dbus_message_iter_next(&entry);
              readAdapter(adapters, path, entry);
              dbus_message_iter_next(&objects);
            }
          }
          dbus_message_unref(reply);
        }
      }
      dbus_connection_unref(bus);
      return adapters;
    }

    void updateAvailability (DBusMessage* message) {
      DBusMessageIter fields;
      if (!dbus_message_iter_init(message, &fields)) return;
      const bool previous = anyPowered(adapterPower);
      if (dbus_message_is_signal(message, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        const char* name = nullptr;
        const char* previousOwner = nullptr;
        const char* owner = nullptr;
        if (!dbus_message_get_args(message, nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &previousOwner,
                                   DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID) || strcmp(name, "org.bluez") != 0) return;
        if (*owner) adapterPower = readAdapters();
        else adapterPower.clear();
      } else if (dbus_message_is_signal(message, "org.freedesktop.DBus.ObjectManager", "InterfacesAdded") &&
                 dbus_message_has_signature(message, "oa{sa{sv}}")) {
        const char* path = nullptr;
        dbus_message_iter_get_basic(&fields, &path);
        dbus_message_iter_next(&fields);
        readAdapter(adapterPower, path, fields);
      } else if (dbus_message_is_signal(message, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved") &&
                 dbus_message_has_signature(message, "oas")) {
        const char* path = nullptr;
        dbus_message_iter_get_basic(&fields, &path);
        dbus_message_iter_next(&fields);
        DBusMessageIter names;
        dbus_message_iter_recurse(&fields, &names);
        while (dbus_message_iter_get_arg_type(&names) == DBUS_TYPE_STRING) {
          const char* name = nullptr;
          dbus_message_iter_get_basic(&names, &name);
          if (strcmp(name, "org.bluez.Adapter1") == 0) adapterPower.erase(path);
          dbus_message_iter_next(&names);
        }
      } else if (dbus_message_is_signal(message, "org.freedesktop.DBus.Properties", "PropertiesChanged") &&
                 dbus_message_has_signature(message, "sa{sv}as")) {
        const char* name = nullptr;
        dbus_message_iter_get_basic(&fields, &name);
        if (strcmp(name, "org.bluez.Adapter1") != 0) return;
        dbus_message_iter_next(&fields);
        if (const auto power = poweredProperty(fields)) {
          adapterPower[dbus_message_get_path(message)] = *power;
        } else {
          dbus_message_iter_next(&fields);
          DBusMessageIter names;
          dbus_message_iter_recurse(&fields, &names);
          while (dbus_message_iter_get_arg_type(&names) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&names, &name);
            if (strcmp(name, "Powered") == 0) adapterPower = readAdapters();
            dbus_message_iter_next(&names);
          }
        }
      }
      const bool available = anyPowered(adapterPower);
      if (previous != available) reportAvailability(svc, available);
    }

    std::unordered_map<std::string, std::string> devices; // address -> object path
    std::unordered_map<std::string, oro::runtime::Function<void(bool)>> awaitingServices;
    std::unordered_map<std::string, std::tuple<std::string, std::string, std::string>> notifyMap; // charPath -> (deviceId, serviceUuid, charUuid)

    struct SeenDevice {
      std::chrono::steady_clock::time_point lastEmit;
      String name;
      int rssi = 0;
    };

    Bluetooth::ParsedRequestDeviceOptions requestFilters;
    std::unordered_map<std::string, SeenDevice> seenDevices;
    int deviceEmitIntervalMs = 1000;
    int deviceEmitRssiDelta = 4;
    uint64_t discoveryTimer = 0;

    static inline std::string toLower(const std::string& s) { std::string o; o.resize(s.size()); std::transform(s.begin(), s.end(), o.begin(), [](unsigned char c) { return (char) ::tolower(c); }); return o; }
    static inline std::string to128 (const std::string& in) {
      if (in.size() == 4) {
        char buf[37];
        snprintf(buf, sizeof(buf), "0000%s-0000-1000-8000-00805f9b34fb", in.c_str());
        return toLower(buf);
      }
      return toLower(in);
    }

    static DBusHandlerResult onSignal (DBusConnection* c, DBusMessage* m, void* u) {
      auto* self = static_cast<LinuxBackend*>(u);
      if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_SIGNAL) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
      std::shared_ptr<DBusMessage> message(dbus_message_ref(m), dbus_message_unref);
      self->svc.queue.push([self, message] { self->handleSignal(message.get()); });
      return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    DBusHandlerResult handleSignal (DBusMessage* m) {
      auto* self = this;
      updateAvailability(m);
      const char* ifaceProps = "org.freedesktop.DBus.Properties";
      const char* ifaceOM = "org.freedesktop.DBus.ObjectManager";
      const bool added = dbus_message_is_signal(m, ifaceOM, "InterfacesAdded");
      if (added || dbus_message_is_signal(m, ifaceOM, "InterfacesRemoved")) {
        DBusMessageIter fields;
        if (dbus_message_iter_init(m, &fields) && dbus_message_iter_get_arg_type(&fields) == DBUS_TYPE_OBJECT_PATH) {
          const char* path = nullptr;
          dbus_message_iter_get_basic(&fields, &path);
          if (path) {
            const String object(path);
            for (const auto& [address, device] : devices) {
              if (object.starts_with(device + "/service")) {
                svc.servicesChanged(address);
                break;
              }
            }
            if (added && (choosing || !watched.empty())) enumerateAndEmit(path);
          }
        }
        return DBUS_HANDLER_RESULT_HANDLED;
      }
      if (dbus_message_is_signal(m, ifaceProps, "PropertiesChanged")) {
        const char* objPath = dbus_message_get_path(m);
        const char* iface = nullptr;
        DBusMessageIter it;
        if (!dbus_message_iter_init(m, &it)) {
          return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
          dbus_message_iter_get_basic(&it, &iface);
          dbus_message_iter_next(&it);
        }
        if (!iface) {
          return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
          return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(iface, "org.bluez.Adapter1") == 0 && !watched.empty() && objPath && adapterPath == objPath) {
          DBusMessageIter entries;
          dbus_message_iter_recurse(&it, &entries);
          while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter pair, value;
            dbus_message_iter_recurse(&entries, &pair);
            const char* key = nullptr;
            dbus_message_iter_get_basic(&pair, &key);
            dbus_message_iter_next(&pair);
            dbus_message_iter_recurse(&pair, &value);
            if (key && strcmp(key, "Powered") == 0 && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
              dbus_bool_t powered;
              dbus_message_iter_get_basic(&value, &powered);
              if (!powered) {
                for (const auto& address : watched) svc.watchEnded(address);
                watched.clear();
              }
            }
            dbus_message_iter_next(&entries);
          }
        }
        // Handle characteristic value updates
        if (std::string(iface) == "org.bluez.GattCharacteristic1") {
          DBusMessageIter a;
          dbus_message_iter_recurse(&it, &a);
          while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter de;
            dbus_message_iter_recurse(&a, &de);
            const char* key = nullptr;
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_STRING) {
              dbus_message_iter_get_basic(&de, &key);
            }
            dbus_message_iter_next(&de);
            if (!key || std::string(key) != "Value") {
              dbus_message_iter_next(&a);
              continue;
            }
            if (dbus_message_iter_get_arg_type(&de) != DBUS_TYPE_VARIANT) {
              dbus_message_iter_next(&a);
              continue;
            }
            DBusMessageIter var;
            dbus_message_iter_recurse(&de, &var);
            if (dbus_message_iter_get_arg_type(&var) != DBUS_TYPE_ARRAY) {
              dbus_message_iter_next(&a);
              continue;
            }
            DBusMessageIter bytes;
            dbus_message_iter_recurse(&var, &bytes);
            std::vector<unsigned char> buf;
            while (dbus_message_iter_get_arg_type(&bytes) == DBUS_TYPE_BYTE) {
              unsigned char b = 0;
              dbus_message_iter_get_basic(&bytes, &b);
              buf.push_back(b);
              dbus_message_iter_next(&bytes);
            }
            // Map char path to ids
            auto itn = self->notifyMap.find(objPath ? objPath : "");
            if (itn != self->notifyMap.end()) {
              const auto& [dev, svcUuid, chrUuid] = itn->second;
              oro::runtime::bytes::Buffer val(buf.size());
              if (!buf.empty()) {
                memcpy(val.data(), buf.data(), buf.size());
              }
              self->svc.notifyCharacteristicValue(dev, svcUuid, chrUuid, val);
            }
            break;
          }
          return DBUS_HANDLER_RESULT_HANDLED;
        }
        // Handle device connection state changes and emit gattserverdisconnected
        if (std::string(iface) == "org.bluez.Device1") {
          bool advertisement = false;
          DBusMessageIter a;
          dbus_message_iter_recurse(&it, &a);
          while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter de;
            dbus_message_iter_recurse(&a, &de);
            const char* key = nullptr;
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_STRING) {
              dbus_message_iter_get_basic(&de, &key);
            }
            dbus_message_iter_next(&de);
            if (key && (strcmp(key, "RSSI") == 0 || strcmp(key, "ManufacturerData") == 0 ||
                strcmp(key, "ServiceData") == 0 || strcmp(key, "AdvertisingData") == 0 ||
                strcmp(key, "AdvertisingFlags") == 0 || strcmp(key, "TxPower") == 0)) {
              advertisement = true;
            }
            if (!key || (strcmp(key, "Connected") != 0 && strcmp(key, "ServicesResolved") != 0)) {
              dbus_message_iter_next(&a);
              continue;
            }
            if (dbus_message_iter_get_arg_type(&de) != DBUS_TYPE_VARIANT) {
              dbus_message_iter_next(&a);
              continue;
            }
            DBusMessageIter var;
            dbus_message_iter_recurse(&de, &var);
            if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
              dbus_bool_t value = false;
              dbus_message_iter_get_basic(&var, &value);
              const bool linkLost = strcmp(key, "Connected") == 0 && !value;
              const bool resolved = strcmp(key, "ServicesResolved") == 0 && value;
              if (linkLost || resolved) {
                for (const auto& kv : self->devices) {
                  if (kv.second == (objPath ? objPath : "")) {
                    auto pending = awaitingServices.extract(kv.first);
                    if (pending) pending.mapped()(resolved);
                    if (linkLost) self->svc.disconnected(kv.first);
                    break;
                  }
                }
              }
            }
            dbus_message_iter_next(&a);
          }
          if (choosing || (!watched.empty() && advertisement)) enumerateAndEmit(advertisement ? objPath : nullptr);
          return DBUS_HANDLER_RESULT_HANDLED;
        }
        return DBUS_HANDLER_RESULT_HANDLED;
      }
      return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    void startPump () {
      if (!signals || pumping) return;
      pumping = true;
      pump = std::thread([this]() {
        while (pumping) {
          dbus_connection_read_write_dispatch(signals, 100);
        }
      });
    }

    bool ensureAdapter () {
      if (!conn) {
        return false;
      }
      if (!adapterPath.empty()) {
        return true;
      }

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects"
      );
      if (!msg) {
        return false;
      }

      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
      dbus_message_unref(msg);
      if (!reply) {
        return false;
      }

      DBusMessageIter it;
      dbus_message_iter_init(reply, &it);
      if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
          DBusMessageIter de;
          dbus_message_iter_recurse(&arr, &de);
          const char* path = nullptr;
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
            dbus_message_iter_get_basic(&de, &path);
          }
          dbus_message_iter_next(&de);
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
            DBusMessageIter ifs;
            dbus_message_iter_recurse(&de, &ifs);
            while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter ide;
              dbus_message_iter_recurse(&ifs, &ide);
              const char* iface = nullptr;
              if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&ide, &iface);
              }
              if (iface && std::string(iface) == "org.bluez.Adapter1") {
                adapterPath = path ? path : "";
                break;
              }
              dbus_message_iter_next(&ifs);
            }
          }
          if (!adapterPath.empty()) {
            break;
          }
          dbus_message_iter_next(&arr);
        }
      }

      dbus_message_unref(reply);
      return !adapterPath.empty();
    }

    bool setDiscoveryFilter (const Bluetooth::ParsedRequestDeviceOptions& filters, bool duplicates = false) {
      if (!ensureAdapter()) return false;
      DBusMessage* msg = dbus_message_new_method_call("org.bluez", adapterPath.c_str(), "org.bluez.Adapter1", "SetDiscoveryFilter");
      if (!msg) return false;
      DBusMessageIter it; dbus_message_iter_init_append(msg, &it);
      DBusMessageIter dict; dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
      // Transport: le
      {
        DBusMessageIter entry; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        const char* key = "Transport"; dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        DBusMessageIter var; dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
        const char* le = "le"; dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &le);
        dbus_message_iter_close_container(&entry, &var);
        dbus_message_iter_close_container(&dict, &entry);
      }
      if (duplicates) {
        DBusMessageIter entry, value;
        dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        const char* key = "DuplicateData";
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &value);
        dbus_bool_t enabled = true;
        dbus_message_iter_append_basic(&value, DBUS_TYPE_BOOLEAN, &enabled);
        dbus_message_iter_close_container(&entry, &value);
        dbus_message_iter_close_container(&dict, &entry);
      }
      // UUIDs from filters
      std::vector<std::string> uuids;
	      std::unordered_set<std::string> seenServices;
	      for (const auto& filter : filters.filters) {
	        for (const auto& service : filter.services) {
	          std::string normalized = service.c_str();
	          if (seenServices.insert(normalized).second) {
	            uuids.push_back(normalized);
	          }
	        }
	      }
      if (!uuids.empty() && std::all_of(filters.filters.begin(), filters.filters.end(),
          [](const auto& filter) { return !filter.services.empty(); })) {
        DBusMessageIter entry; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        const char* key = "UUIDs"; dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        DBusMessageIter var; dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &var);
        DBusMessageIter arr; dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr);
        for (auto &u : uuids) { const char* s = u.c_str(); dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &s); }
        dbus_message_iter_close_container(&var, &arr);
        dbus_message_iter_close_container(&entry, &var);
        dbus_message_iter_close_container(&dict, &entry);
      }
      // Pattern from a single-name filter (name or namePrefix)
      if (!filters.acceptAllDevices && filters.filters.size() == 1) {
        const auto& filter = filters.filters.front();
        std::string pattern;
        if (filter.hasName) {
          pattern = filter.name.c_str();
        } else if (filter.hasNamePrefix) {
          pattern = filter.namePrefix.c_str();
        }
        if (!pattern.empty()) {
          DBusMessageIter entry; dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
          const char* key = "Pattern"; dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
          DBusMessageIter var; dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
          const char* p = pattern.c_str(); dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &p);
          dbus_message_iter_close_container(&entry, &var);
          dbus_message_iter_close_container(&dict, &entry);
        }
      }
      dbus_message_iter_close_container(&it, &dict);
      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 1500, nullptr);
      dbus_message_unref(msg);
      const bool ok = (reply != nullptr);
      if (reply) dbus_message_unref(reply);
      return ok;
    }

    bool startDiscovery () {
      if (!ensureAdapter()) return false;
      DBusMessage* msg = dbus_message_new_method_call("org.bluez", adapterPath.c_str(), "org.bluez.Adapter1", "StartDiscovery");
      if (!msg) return false;
      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 1500, nullptr);
      dbus_message_unref(msg);
      const bool ok = (reply != nullptr);
      if (reply) dbus_message_unref(reply);
      return ok;
    }
    void stopDiscovery () {
      if (!ensureAdapter()) {
        return;
      }

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        adapterPath.c_str(),
        "org.bluez.Adapter1",
        "StopDiscovery"
      );
      if (!msg) {
        return;
      }

      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 1500, nullptr);
      dbus_message_unref(msg);
      if (reply) {
        dbus_message_unref(reply);
      }
    }

    void cancelDiscoveryTimer () {
      if (discoveryTimer) svc.services.timers.clearTimeout(discoveryTimer);
      discoveryTimer = 0;
    }

    void notifyAbort (const char* type, const char* message) {
      cancelDiscoveryTimer();
      if (watched.empty()) stopDiscovery();
      if (this->choosing && this->pendingCb) {
        this->pendingCb(this->pendingSeq, makeError(type, message), oro::runtime::QueuedResponse{});
      }
      this->choosing = false;
      this->pendingSeq.clear();
      this->pendingCb = nullptr;
      this->seenDevices.clear();
    }

    bool startDiscoveryWithTimer (int timeoutMs) {
      if (watched.empty() && !this->setDiscoveryFilter(this->requestFilters)) {
        notifyAbort("OperationError", "Failed to set discovery filter");
        return false;
      }
      if (watched.empty() && !this->startDiscovery()) {
        notifyAbort("OperationError", "Failed to start discovery");
        return false;
      }
      this->enumerateAndEmit();
      svc.chooserStarted(pendingSeq);

      discoveryTimer = svc.services.timers.setTimeout(timeoutMs, [this, key = pendingSeq] {
        svc.queue.push([this, key] {
          if (choosing && pendingSeq == key) notifyAbort("NotFoundError", "Bluetooth discovery timed out");
        });
      });
      return true;
    }

    // Resolve device object path by Bluetooth address (cache-only)
    std::string devicePathFor (const std::string& addr) const {
      auto it = devices.find(addr);
      return it == devices.end() ? std::string("") : it->second;
    }

    // Query BlueZ for all managed objects and refresh caches (devices map)
    void refreshObjects () {
      if (!conn) {
        return;
      }

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects"
      );
      if (!msg) {
        return;
      }

      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
      dbus_message_unref(msg);
      if (!reply) {
        return;
      }

      devices.clear();
      DBusMessageIter it;
      dbus_message_iter_init(reply, &it);
      if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
          DBusMessageIter de;
          dbus_message_iter_recurse(&arr, &de);
          const char* path = nullptr;
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
            dbus_message_iter_get_basic(&de, &path);
          }
          dbus_message_iter_next(&de);
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
            DBusMessageIter ifs;
            dbus_message_iter_recurse(&de, &ifs);
            while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter ide;
              dbus_message_iter_recurse(&ifs, &ide);
              const char* iface = nullptr;
              if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&ide, &iface);
              }
              dbus_message_iter_next(&ide);
              if (iface && std::string(iface) == "org.bluez.Device1") {
                if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
                  DBusMessageIter props;
                  dbus_message_iter_recurse(&ide, &props);
                  while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                    DBusMessageIter pde;
                    dbus_message_iter_recurse(&props, &pde);
                    const char* key = nullptr;
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                      dbus_message_iter_get_basic(&pde, &key);
                    }
                    dbus_message_iter_next(&pde);
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                      DBusMessageIter var;
                      dbus_message_iter_recurse(&pde, &var);
                      if (key && std::string(key) == "Address" && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                        const char* s;
                        dbus_message_iter_get_basic(&var, &s);
                        if (s && path) {
                          devices[s] = path;
                        }
                      }
                    }
                    dbus_message_iter_next(&props);
                  }
                }
              }
              dbus_message_iter_next(&ifs);
            }
          }
          dbus_message_iter_next(&arr);
        }
      }

      dbus_message_unref(reply);
    }

    static String idForPath (const String& uuid, const char* path) {
      const auto* leaf = path ? strrchr(path, '/') : nullptr;
      return leaf ? Bluetooth::attributeId(uuid, leaf + 1) : "";
    }

    // Match the instance, its UUID and its parent before using its D-Bus path.
    bool findServicePath (const std::string& devicePath, const std::string& serviceUuid, std::string& outPath) {
      if (!conn) {
        return false;
      }
      outPath.clear();

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects"
      );
      if (!msg) {
        return false;
      }

      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
      dbus_message_unref(msg);
      if (!reply) {
        return false;
      }

      DBusMessageIter it;
      dbus_message_iter_init(reply, &it);
      if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
          DBusMessageIter de;
          dbus_message_iter_recurse(&arr, &de);
          const char* path = nullptr;
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
            dbus_message_iter_get_basic(&de, &path);
          }
          dbus_message_iter_next(&de);
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
            DBusMessageIter ifs;
            dbus_message_iter_recurse(&de, &ifs);
            bool isSvc = false;
            std::string uuid;
            std::string dev;
            while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter ide;
              dbus_message_iter_recurse(&ifs, &ide);
              const char* iface = nullptr;
              if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&ide, &iface);
              }
              dbus_message_iter_next(&ide);
              if (iface && std::string(iface) == "org.bluez.GattService1") {
                isSvc = true;
                if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
                  DBusMessageIter props;
                  dbus_message_iter_recurse(&ide, &props);
                  while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                    DBusMessageIter pde;
                    dbus_message_iter_recurse(&props, &pde);
                    const char* key = nullptr;
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                      dbus_message_iter_get_basic(&pde, &key);
                    }
                    dbus_message_iter_next(&pde);
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                      DBusMessageIter var;
                      dbus_message_iter_recurse(&pde, &var);
                      int t = dbus_message_iter_get_arg_type(&var);
                      if (key && std::string(key) == "UUID" && t == DBUS_TYPE_STRING) {
                        const char* s;
                        dbus_message_iter_get_basic(&var, &s);
                        if (s) {
                          uuid = toLower(s);
                        }
                      } else if (key && std::string(key) == "Device" && t == DBUS_TYPE_OBJECT_PATH) {
                        const char* s;
                        dbus_message_iter_get_basic(&var, &s);
                        if (s) {
                          dev = s;
                        }
                      }
                    }
                    dbus_message_iter_next(&props);
                  }
                }
              }
              dbus_message_iter_next(&ifs);
            }
            if (isSvc && dev == devicePath && idForPath(uuid, path) == serviceUuid) {
              outPath = path ? path : "";
              break;
            }
          }
          if (!outPath.empty()) {
            break;
          }
          dbus_message_iter_next(&arr);
        }
      }

      dbus_message_unref(reply);
      return !outPath.empty();
    }

    // Find characteristic object path by UUID and its parent service path
    bool findCharPath (const std::string& servicePath, const std::string& charUuid, std::string& outCharPath) {
      if (!conn) {
        return false;
      }
      outCharPath.clear();

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects"
      );
      if (!msg) {
        return false;
      }

      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
      dbus_message_unref(msg);
      if (!reply) {
        return false;
      }

      DBusMessageIter it;
      dbus_message_iter_init(reply, &it);
      if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
          DBusMessageIter de;
          dbus_message_iter_recurse(&arr, &de);
          const char* path = nullptr;
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
            dbus_message_iter_get_basic(&de, &path);
          }
          dbus_message_iter_next(&de);
          if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
            DBusMessageIter ifs;
            dbus_message_iter_recurse(&de, &ifs);
            bool isChar = false;
            std::string uuid;
            std::string svc;
            while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter ide;
              dbus_message_iter_recurse(&ifs, &ide);
              const char* iface = nullptr;
              if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&ide, &iface);
              }
              dbus_message_iter_next(&ide);
              if (iface && std::string(iface) == "org.bluez.GattCharacteristic1") {
                isChar = true;
                if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
                  DBusMessageIter props;
                  dbus_message_iter_recurse(&ide, &props);
                  while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                    DBusMessageIter pde;
                    dbus_message_iter_recurse(&props, &pde);
                    const char* key = nullptr;
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                      dbus_message_iter_get_basic(&pde, &key);
                    }
                    dbus_message_iter_next(&pde);
                    if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                      DBusMessageIter var;
                      dbus_message_iter_recurse(&pde, &var);
                      int t = dbus_message_iter_get_arg_type(&var);
                      if (key && std::string(key) == "UUID" && t == DBUS_TYPE_STRING) {
                        const char* s;
                        dbus_message_iter_get_basic(&var, &s);
                        if (s) {
                          uuid = toLower(s);
                        }
                      } else if (key && std::string(key) == "Service" && t == DBUS_TYPE_OBJECT_PATH) {
                        const char* s;
                        dbus_message_iter_get_basic(&var, &s);
                        if (s) {
                          svc = s;
                        }
                      }
                    }
                    dbus_message_iter_next(&props);
                  }
                }
              }
              dbus_message_iter_next(&ifs);
            }
            if (isChar && svc == servicePath && idForPath(uuid, path) == charUuid) {
              outCharPath = path ? path : "";
              break;
            }
          }
          if (!outCharPath.empty()) {
            break;
          }
          dbus_message_iter_next(&arr);
        }
      }

      dbus_message_unref(reply);
      return !outCharPath.empty();
    }

    // Utility to call method with string signature
	    bool callNoReply (const char* bus, const char* path, const char* iface, const char* method) {
	      if (!conn) {
	        return false;
	      }
	      DBusMessage* msg = dbus_message_new_method_call(bus, path, iface, method);
	      if (!msg) {
	        return false;
	      }
	      dbus_connection_send(conn, msg, nullptr);
	      dbus_connection_flush(conn);
	      dbus_message_unref(msg);
	      return true;
    }

    bool matchesFilters(const std::string& devName, const std::vector<std::string>& devUUIDs, const std::unordered_map<uint16_t, std::vector<uint8_t>>& devMfgData,
      const Map<String, Vector<uint8_t>>& serviceData) const {
      Vector<String> services;
      services.reserve(devUUIDs.size());
      for (const auto& uuid : devUUIDs) {
        services.push_back(String(uuid.c_str()));
      }

      Map<uint16_t, Vector<uint8_t>> manufacturerData;
      for (const auto& entry : devMfgData) {
        Vector<uint8_t> bytes;
        bytes.reserve(entry.second.size());
        for (auto b : entry.second) bytes.push_back(b);
        manufacturerData[entry.first] = bytes;
      }

      return Bluetooth::anyFilterMatches(
        requestFilters,
        String(devName.c_str()),
        services,
        manufacturerData, serviceData
      );
    }

    void enumerateAndEmit (const char* observedPath = nullptr) {
      DBusError err; dbus_error_init(&err);
	      DBusConnection* conn = dbus_bus_get(DBUS_BUS_SYSTEM, &err);
	      if (!conn) {
	        return;
	      }

      DBusMessage* msg = dbus_message_new_method_call(
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects"
      );
	      if (!msg) {
	        dbus_connection_unref(conn);
	        return;
	      }
      DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, &err);
      dbus_message_unref(msg);
	      if (!reply) {
	        dbus_connection_unref(conn);
	        return;
	      }

      DBusMessageIter it; dbus_message_iter_init(reply, &it);
	      if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
	        dbus_message_unref(reply);
	        dbus_connection_unref(conn);
	        return;
	      }
      DBusMessageIter arr; dbus_message_iter_recurse(&it, &arr);
      while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter de; dbus_message_iter_recurse(&arr, &de);
        const char* objPath = nullptr;
        if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
          dbus_message_iter_get_basic(&de, &objPath);
          dbus_message_iter_next(&de);
        }
        if (!objPath || dbus_message_iter_get_arg_type(&de) != DBUS_TYPE_ARRAY) {
          dbus_message_iter_next(&arr);
          continue;
        }
        DBusMessageIter ifs; dbus_message_iter_recurse(&de, &ifs);
        while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
          DBusMessageIter ide;
          dbus_message_iter_recurse(&ifs, &ide);
          const char* iface = nullptr;
          if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&ide, &iface);
          }
          dbus_message_iter_next(&ide);
          if (iface && std::string(iface) == "org.bluez.Device1") {
            std::string address;
            std::string name;
            int rssi = 0;
            bool haveRssi = false;
            std::optional<int> appearance, txPower;
            dbus_bool_t connected = false;
            std::vector<std::string> uuids;
            std::unordered_map<uint16_t, std::vector<uint8_t>> mfgData;
            Map<String, Vector<uint8_t>> serviceData;
            if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
              DBusMessageIter props; dbus_message_iter_recurse(&ide, &props);
              while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter pde;
                dbus_message_iter_recurse(&props, &pde);
                const char* key = nullptr;
                if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                  dbus_message_iter_get_basic(&pde, &key);
                }
                dbus_message_iter_next(&pde);
                if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                  DBusMessageIter var;
                  dbus_message_iter_recurse(&pde, &var);
                  int t = dbus_message_iter_get_arg_type(&var);
                  if (key && std::string(key) == "Address" && t == DBUS_TYPE_STRING) {
                    const char* s;
                    dbus_message_iter_get_basic(&var, &s);
                    if (s) {
                      address = s;
                    }
                  } else if (key && strcmp(key, "Connected") == 0 && t == DBUS_TYPE_BOOLEAN) {
                    dbus_message_iter_get_basic(&var, &connected);
                  } else if (key && std::string(key) == "Name" && t == DBUS_TYPE_STRING) {
                    const char* s;
                    dbus_message_iter_get_basic(&var, &s);
                    if (s) {
                      name = s;
                    }
                  } else if (key && std::string(key) == "UUIDs" && t == DBUS_TYPE_ARRAY) {
                    DBusMessageIter uarr;
                    dbus_message_iter_recurse(&var, &uarr);
                    while (dbus_message_iter_get_arg_type(&uarr) == DBUS_TYPE_STRING) {
                      const char* s = nullptr;
                      dbus_message_iter_get_basic(&uarr, &s);
                      if (s) {
                        uuids.push_back(to128(s));
                      }
                      dbus_message_iter_next(&uarr);
                    }
                  } else if (key && std::string(key) == "ServiceData" && t == DBUS_TYPE_ARRAY) {
                    DBusMessageIter entries;
                    dbus_message_iter_recurse(&var, &entries);
                    while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY) {
                      DBusMessageIter pair;
                      dbus_message_iter_recurse(&entries, &pair);
                      const char* uuid = nullptr;
                      dbus_message_iter_get_basic(&pair, &uuid);
                      dbus_message_iter_next(&pair);
                      DBusMessageIter data, bytes;
                      dbus_message_iter_recurse(&pair, &data);
                      dbus_message_iter_recurse(&data, &bytes);
                      auto& payload = serviceData[Bluetooth::normalizeUUID(uuid)];
                      while (dbus_message_iter_get_arg_type(&bytes) == DBUS_TYPE_BYTE) {
                        uint8_t b;
                        dbus_message_iter_get_basic(&bytes, &b);
                        payload.push_back(b);
                        dbus_message_iter_next(&bytes);
                      }
                      dbus_message_iter_next(&entries);
                    }
                  } else if (key && std::string(key) == "ManufacturerData" && t == DBUS_TYPE_ARRAY) {
                    // a{qv} → capture data bytes for each company id
                    DBusMessageIter mdarr;
                    dbus_message_iter_recurse(&var, &mdarr);
                    while (dbus_message_iter_get_arg_type(&mdarr) == DBUS_TYPE_DICT_ENTRY) {
                      DBusMessageIter mde;
                      dbus_message_iter_recurse(&mdarr, &mde);
                      uint16_t cid = 0;
                      if (dbus_message_iter_get_arg_type(&mde) == DBUS_TYPE_UINT16) {
                        dbus_message_iter_get_basic(&mde, &cid);
                      }
                      if (dbus_message_iter_get_arg_type(&mde) != DBUS_TYPE_UINT16) {
                        dbus_message_iter_next(&mdarr);
                        continue;
                      }
                      dbus_message_iter_next(&mde);
                      if (dbus_message_iter_get_arg_type(&mde) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter v;
                        dbus_message_iter_recurse(&mde, &v);
                        if (dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_ARRAY) {
                          DBusMessageIter by;
                          dbus_message_iter_recurse(&v, &by);
                          std::vector<uint8_t> bytes;
                          while (dbus_message_iter_get_arg_type(&by) == DBUS_TYPE_BYTE) {
                            unsigned char b = 0;
                            dbus_message_iter_get_basic(&by, &b);
                            bytes.push_back(b);
                            dbus_message_iter_next(&by);
                          }
                          mfgData[cid] = std::move(bytes);
                        }
                      }
                      dbus_message_iter_next(&mdarr);
                    }
                  } else if (key && strcmp(key, "Appearance") == 0 && t == DBUS_TYPE_UINT16) {
                    dbus_uint16_t value;
                    dbus_message_iter_get_basic(&var, &value);
                    appearance = value;
                  } else if (key && strcmp(key, "TxPower") == 0 && t == DBUS_TYPE_INT16) {
                    dbus_int16_t value;
                    dbus_message_iter_get_basic(&var, &value);
                    txPower = value;
                  } else if (key && std::string(key) == "RSSI" && (t == DBUS_TYPE_INT16 || t == DBUS_TYPE_INT32)) {
                    if (t == DBUS_TYPE_INT16) {
                      dbus_int16_t value = 0;
                      dbus_message_iter_get_basic(&var, &value);
                      rssi = value;
                    } else {
                      dbus_int32_t value = 0;
                      dbus_message_iter_get_basic(&var, &value);
                      rssi = value;
                    }
                    haveRssi = true;
                  }
                }
                dbus_message_iter_next(&props);
              }
            }
            const bool visible = connected || haveRssi || (observedPath && strcmp(observedPath, objPath) == 0);
            if (observedPath && objPath && strcmp(observedPath, objPath) == 0 && watched.contains(address)) {
              Bluetooth::Advertisement event{address, name, uuids, {}, serviceData};
              for (const auto& [company, bytes] : mfgData) event.manufacturer[company] = bytes;
              if (haveRssi) event.rssi = rssi;
              event.appearance = appearance;
              event.txPower = txPower;
              svc.advertisement(event);
            }
            if (choosing && visible && !address.empty() && matchesFilters(name, uuids, mfgData, serviceData)) {
              const auto now = std::chrono::steady_clock::now();
              const String currentName(name.c_str());
              bool shouldEmit = false;
              auto itSeen = this->seenDevices.find(address);
              if (itSeen == this->seenDevices.end()) {
                shouldEmit = true;
              } else {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - itSeen->second.lastEmit).count();
                const bool nameChanged = itSeen->second.name != currentName;
                bool rssiChanged = false;
                if (haveRssi) {
                  rssiChanged = std::abs(itSeen->second.rssi - rssi) >= this->deviceEmitRssiDelta;
                }
                if (elapsed >= this->deviceEmitIntervalMs || nameChanged || rssiChanged) {
                  shouldEmit = true;
                }
              }

              if (shouldEmit) {
                int emitRssi = 0;
                if (haveRssi) {
                  emitRssi = rssi;
                } else if (itSeen != this->seenDevices.end()) {
                  emitRssi = itSeen->second.rssi;
                }

                this->seenDevices[address] = SeenDevice {
                  .lastEmit = now,
                  .name = currentName,
                  .rssi = emitRssi
                };

                Bluetooth::Advertisement packet{address, currentName, uuids, {}, serviceData};
                for (const auto& [company, value] : mfgData) packet.manufacturer[company] = value;
                svc.discovered(pendingSeq, packet);
              }
            }
          }
          dbus_message_iter_next(&ifs);
        }
        dbus_message_iter_next(&arr);
      }
      dbus_message_unref(reply);
      dbus_connection_unref(conn);
    }

    public:
      explicit LinuxBackend (Bluetooth& s) : svc(s) {
        std::call_once(g_dbusThreadsInitFlag, [] { dbus_threads_init_default(); });
        conn = dbus_bus_get(DBUS_BUS_SYSTEM, nullptr);
        signals = dbus_bus_get_private(DBUS_BUS_SYSTEM, nullptr);
        if (signals) {
          dbus_connection_set_exit_on_disconnect(signals, false);
          dbus_bus_add_match(signals, "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'", nullptr);
          dbus_bus_add_match(signals, "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'", nullptr);
          dbus_bus_add_match(signals, "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager',member='InterfacesRemoved'", nullptr);
          dbus_bus_add_match(signals, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'", nullptr);
          adapterPower = readAdapters();
          dbus_connection_add_filter(signals, &onSignal, this, nullptr);
          startPump();
        }
      }
      ~LinuxBackend () override {
        pumping = false;
        if (pump.joinable()) pump.join();
        if (signals) {
          dbus_connection_remove_filter(signals, &onSignal, this);
          dbus_connection_close(signals);
          dbus_connection_unref(signals);
        }
        if (conn) dbus_connection_unref(conn);
      }

      bool setAvailabilityEventsEnabled (bool) override {
        return signals && dbus_connection_get_is_connected(signals);
      }

      void getAvailability (const String& seq, const Bluetooth::Callback cb) const override {
        const bool available = svc.context.getRuntime()->hasPermission("bluetooth") &&
          (signals && dbus_connection_get_is_connected(signals) ? anyPowered(adapterPower) : anyPowered(readAdapters()));
        cb(seq, JSON::Object::Entries{{"data", JSON::Object::Entries{{"available", available}}}}, {});
      }

      void requestDevice (const oro::runtime::String& seq, const JSON::Any& options, const oro::runtime::core::Service::Callback cb) override {
      auto matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::All;
      this->deviceEmitIntervalMs = 1000;
      this->deviceEmitRssiDelta = 4;
      if (auto runtime = svc.context.getRuntime()) {
        const auto& cfg = runtime->userConfig;
        if (cfg.contains("web_bluetooth_services_match")) {
          const auto mode = oro::runtime::string::toLowerCase(cfg.at("web_bluetooth_services_match"));
          if (mode == "any") {
            matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::Any;
          }
        }
        if (cfg.contains("web_bluetooth_emit_interval_ms")) {
          try {
            this->deviceEmitIntervalMs = std::max(100, std::stoi(cfg.at("web_bluetooth_emit_interval_ms")));
          } catch (...) {
            this->deviceEmitIntervalMs = 1000;
          }
        }
        if (cfg.contains("web_bluetooth_emit_rssi_delta")) {
          try {
            this->deviceEmitRssiDelta = std::max(1, std::stoi(cfg.at("web_bluetooth_emit_rssi_delta")));
          } catch (...) {
            this->deviceEmitRssiDelta = 4;
          }
        }
      }

      JSON::Object error;
      Bluetooth::ParsedRequestDeviceOptions parsed;
      if (!Bluetooth::parseRequestDeviceOptions(options, parsed, &error, matchMode)) {
        cb(seq, JSON::Object::Entries {{"err", error}}, oro::runtime::QueuedResponse{});
        return;
      }

      this->requestFilters = parsed;

      choosing = true;
      this->seenDevices.clear();
      pendingSeq = seq;
      pendingCb = cb;


      int timeoutMs = this->requestFilters.timeoutMs;
      if (timeoutMs <= 0) {
        auto rt = svc.context.getRuntime();
        if (rt && rt->userConfig.contains("web_bluetooth_timeout_ms")) {
          try {
            timeoutMs = std::stoi(rt->userConfig.at("web_bluetooth_timeout_ms"));
          } catch (...) {
            timeoutMs = -1;
          }
        }
      }
      if (timeoutMs <= 0) {
        timeoutMs = 120000;
      }
      startDiscoveryWithTimer(timeoutMs);
      }

      void gattConnect (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string path = devicePathFor(deviceId);
        if (path.empty()) { cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{}); return; }
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", path.c_str(), "org.bluez.Device1", "Connect");
        if (!msg) { cb(seq, makeError("OperationError", "Connect allocation failed"), oro::runtime::QueuedResponse{}); return; }
        DBusError err; dbus_error_init(&err);
        DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 4000, &err);
        dbus_message_unref(msg);
        if (!reply) {
          const auto error = makeError("NetworkError", err.message ? err.message : "Connect failed");
          if (dbus_error_has_name(&err, DBUS_ERROR_NO_REPLY)) {
            // BlueZ continues a Connect attempt after the D-Bus caller times out.
            gattDisconnect("", deviceId, [](auto, auto, auto) {});
          }
          dbus_error_free(&err);
          cb(seq, error, {});
          return;
        }
        dbus_message_unref(reply);

        // BlueZ can acknowledge Connect before exporting the remote GATT attributes.
        const char* interface = "org.bluez.Device1";
        const char* property = "ServicesResolved";
        msg = dbus_message_new_method_call("org.bluez", path.c_str(), DBUS_INTERFACE_PROPERTIES, "Get");
        reply = nullptr;
        if (msg) {
          if (dbus_message_append_args(msg, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID)) {
            reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
          }
          dbus_message_unref(msg);
        }
        dbus_bool_t resolved = false;
        bool valid = false;
        if (reply) {
          DBusMessageIter outer, inner;
          if (dbus_message_has_signature(reply, "v") && dbus_message_iter_init(reply, &outer)) {
            dbus_message_iter_recurse(&outer, &inner);
            valid = dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_BOOLEAN;
            if (valid) dbus_message_iter_get_basic(&inner, &resolved);
          }
          dbus_message_unref(reply);
        }
        if (!valid || (!resolved && !signals)) {
          gattDisconnect("", deviceId, [](auto, auto, auto) {});
          cb(seq, makeError("NetworkError", "Could not determine Bluetooth service discovery state"), {});
          return;
        }
        const auto finish = [seq, cb](bool ready) {
          if (ready) {
            cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, {});
          } else {
            cb(seq, makeError("NetworkError", "Disconnected during Bluetooth service discovery"), {});
          }
        };
        if (resolved) {
          finish(true);
        } else {
          awaitingServices[deviceId] = finish;
        }
      }

      void gattDisconnect (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
        auto pending = awaitingServices.extract(deviceId);
        if (pending) pending.mapped()(false);
        refreshObjects();
        const std::string path = devicePathFor(deviceId);
        if (path.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", path.c_str(), "org.bluez.Device1", "Disconnect");
        if (!msg) { cb(seq, makeError("OperationError", "Disconnect allocation failed"), oro::runtime::QueuedResponse{}); return; }
        if (!callGatt(msg, seq, cb)) return;
        cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
      }

      void gattGetPrimaryServices (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& filter, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects(); const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) { cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{}); return; }
        const bool hasFilter = filter.size() > 0;
        String normalizedFilter;
        if (hasFilter) {
          normalizedFilter = Bluetooth::normalizeUUID(filter);
        }
        // Scan services
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
        if (!msg) {
          cb(seq, makeError("OperationError", "Allocation failed"), oro::runtime::QueuedResponse{});
          return;
        }
        DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
        dbus_message_unref(msg);
        if (!reply) {
          cb(seq, makeError("OperationError", "Query failed"), oro::runtime::QueuedResponse{});
          return;
        }
        JSON::Array arr;
        DBusMessageIter it;
        dbus_message_iter_init(reply, &it);
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
          DBusMessageIter a;
          dbus_message_iter_recurse(&it, &a);
          while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter de;
            dbus_message_iter_recurse(&a, &de);
            const char* path = nullptr;
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
              dbus_message_iter_get_basic(&de, &path);
            }
            dbus_message_iter_next(&de);
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
              DBusMessageIter ifs;
              dbus_message_iter_recurse(&de, &ifs);
              bool isSvc = false;
              std::string uuid;
              std::string dev;
              bool primary = false;
              while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter ide;
                dbus_message_iter_recurse(&ifs, &ide);
                const char* iface = nullptr;
                if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                  dbus_message_iter_get_basic(&ide, &iface);
                }
                dbus_message_iter_next(&ide);
                if (iface && std::string(iface) == "org.bluez.GattService1") {
                  isSvc = true;
                  if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
                    DBusMessageIter props;
                    dbus_message_iter_recurse(&ide, &props);
                    while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                      DBusMessageIter pde;
                      dbus_message_iter_recurse(&props, &pde);
                      const char* key = nullptr;
                      if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                        dbus_message_iter_get_basic(&pde, &key);
                      }
                      dbus_message_iter_next(&pde);
                      if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter var;
                        dbus_message_iter_recurse(&pde, &var);
                        int t = dbus_message_iter_get_arg_type(&var);
                        if (key && std::string(key) == "UUID" && t == DBUS_TYPE_STRING) {
                          const char* s;
                          dbus_message_iter_get_basic(&var, &s);
                          if (s) {
                            uuid = toLower(s);
                          }
                        } else if (key && std::string(key) == "Primary" && t == DBUS_TYPE_BOOLEAN) {
                          dbus_bool_t b;
                          dbus_message_iter_get_basic(&var, &b);
                          primary = b;
                        } else if (key && std::string(key) == "Device" && t == DBUS_TYPE_OBJECT_PATH) {
                          const char* s;
                          dbus_message_iter_get_basic(&var, &s);
                          if (s) {
                            dev = s;
                          }
                        }
                      }
                      dbus_message_iter_next(&props);
                    }
                  }
                }
                dbus_message_iter_next(&ifs);
              }
              if (isSvc && primary && dev == devPath) {
                String normalized = Bluetooth::normalizeUUID(String(uuid.c_str()));
                if (!hasFilter || normalized == normalizedFilter) {
                  arr.push(idForPath(normalized, path));
                }
              }
            }
            dbus_message_iter_next(&a);
          }
        }
        dbus_message_unref(reply);
        if (hasFilter && arr.size() == 0) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        cb(seq, JSON::Object::Entries {{"data", JSON::Object::Entries {{"services", arr}}}}, oro::runtime::QueuedResponse{});
      }

      void serviceGetCharacteristics (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& serviceUuid, const oro::runtime::String& /*characteristic*/, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string svcPath;
        if (!findServicePath(devPath, serviceUuid, svcPath)) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        // Enumerate characteristics beneath service
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
        if (!msg) {
          cb(seq, makeError("OperationError", "Allocation failed"), oro::runtime::QueuedResponse{});
          return;
        }
        DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, nullptr);
        dbus_message_unref(msg);
        if (!reply) {
          cb(seq, makeError("OperationError", "Query failed"), oro::runtime::QueuedResponse{});
          return;
        }
        JSON::Array list;
        JSON::Object propsBy;
        DBusMessageIter it;
        dbus_message_iter_init(reply, &it);
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
          DBusMessageIter a;
          dbus_message_iter_recurse(&it, &a);
          while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter de;
            dbus_message_iter_recurse(&a, &de);
            const char* path = nullptr;
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_OBJECT_PATH) {
              dbus_message_iter_get_basic(&de, &path);
            }
            dbus_message_iter_next(&de);
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_ARRAY) {
              DBusMessageIter ifs;
              dbus_message_iter_recurse(&de, &ifs);
              bool isChar = false;
              std::string uuid;
              std::string svc;
              std::vector<std::string> flags;
              while (dbus_message_iter_get_arg_type(&ifs) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter ide;
                dbus_message_iter_recurse(&ifs, &ide);
                const char* iface = nullptr;
                if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_STRING) {
                  dbus_message_iter_get_basic(&ide, &iface);
                }
                dbus_message_iter_next(&ide);
                if (iface && std::string(iface) == "org.bluez.GattCharacteristic1") {
                  isChar = true;
                  if (dbus_message_iter_get_arg_type(&ide) == DBUS_TYPE_ARRAY) {
                    DBusMessageIter props;
                    dbus_message_iter_recurse(&ide, &props);
                    while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                      DBusMessageIter pde;
                      dbus_message_iter_recurse(&props, &pde);
                      const char* key = nullptr;
                      if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_STRING) {
                        dbus_message_iter_get_basic(&pde, &key);
                      }
                      dbus_message_iter_next(&pde);
                      if (dbus_message_iter_get_arg_type(&pde) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter var;
                        dbus_message_iter_recurse(&pde, &var);
                        int t = dbus_message_iter_get_arg_type(&var);
                        if (key && std::string(key) == "UUID" && t == DBUS_TYPE_STRING) {
                          const char* s;
                          dbus_message_iter_get_basic(&var, &s);
                          if (s) {
                            uuid = toLower(s);
                          }
                        } else if (key && std::string(key) == "Service" && t == DBUS_TYPE_OBJECT_PATH) {
                          const char* s;
                          dbus_message_iter_get_basic(&var, &s);
                          if (s) {
                            svc = s;
                          }
                        } else if (key && std::string(key) == "Flags" && t == DBUS_TYPE_ARRAY) {
                          DBusMessageIter farr;
                          dbus_message_iter_recurse(&var, &farr);
                          while (dbus_message_iter_get_arg_type(&farr) == DBUS_TYPE_STRING) {
                            const char* s = nullptr;
                            dbus_message_iter_get_basic(&farr, &s);
                            if (s) {
                              flags.push_back(toLower(s));
                            }
                            dbus_message_iter_next(&farr);
                          }
                        }
                      }
                      dbus_message_iter_next(&props);
                    }
                  }
                }
                dbus_message_iter_next(&ifs);
              }
              if (isChar && svc == svcPath) {
                const auto id = idForPath(uuid, path);
                list.push(id);
                JSON::Object p = JSON::Object::Entries {{
                  {"broadcast", false},
                  {"read", std::find(flags.begin(), flags.end(), "read") != flags.end()},
                  {"writeWithoutResponse", std::find(flags.begin(), flags.end(), "write-without-response") != flags.end()},
                  {"write", std::find(flags.begin(), flags.end(), "write") != flags.end()},
                  {"notify", std::find(flags.begin(), flags.end(), "notify") != flags.end()},
                  {"indicate", std::find(flags.begin(), flags.end(), "indicate") != flags.end()},
                  {"authenticatedSignedWrites", false},
                  {"reliableWrite", false},
                  {"writableAuxiliaries", false}
                }};
                propsBy.set(id, p);
              }
            }
            dbus_message_iter_next(&a);
          }
        }
        dbus_message_unref(reply);
        cb(seq, JSON::Object::Entries {{"data", JSON::Object::Entries {{"characteristics", list}, {"propertiesByCharacteristic", propsBy}}}}, oro::runtime::QueuedResponse{});
      }

      void characteristicReadValue (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& serviceUuid, const oro::runtime::String& charUuid, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string svcPath;
        if (!findServicePath(devPath, serviceUuid, svcPath)) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string chrPath; if (!findCharPath(svcPath, charUuid, chrPath)) { cb(seq, makeError("NotFoundError", "Characteristic not found"), oro::runtime::QueuedResponse{}); return; }
        transferRead(seq, chrPath, "org.bluez.GattCharacteristic1", cb);
      }

      void transferRead (const String& seq, const String& path, const char* interface, const Bluetooth::Callback& cb) {
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", path.c_str(), interface, "ReadValue");
        if (!msg) { cb(seq, makeError("OperationError", "Allocation failed"), oro::runtime::QueuedResponse{}); return; }
        // Append empty dict options
        DBusMessageIter it; dbus_message_iter_init_append(msg, &it);
        DBusMessageIter opt; dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &opt);
        dbus_message_iter_close_container(&it, &opt);
        DBusError err; dbus_error_init(&err);
        DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 4000, &err);
        dbus_message_unref(msg);
        if (!reply) {
          cb(seq, makeError("OperationError", err.message ? err.message : "ReadValue failed"), oro::runtime::QueuedResponse{});
          dbus_error_free(&err);
          return;
        }
        // Parse ay
        DBusMessageIter rit;
        dbus_message_iter_init(reply, &rit);
        if (dbus_message_iter_get_arg_type(&rit) != DBUS_TYPE_ARRAY) {
          dbus_message_unref(reply);
          cb(seq, makeError("TypeError", "Invalid reply"), oro::runtime::QueuedResponse{});
          return;
        }
        DBusMessageIter bytes;
        dbus_message_iter_recurse(&rit, &bytes);
        std::vector<unsigned char> buf;
        while (dbus_message_iter_get_arg_type(&bytes) == DBUS_TYPE_BYTE) {
          unsigned char b = 0;
          dbus_message_iter_get_basic(&bytes, &b);
          buf.push_back(b);
          dbus_message_iter_next(&bytes);
        }
        dbus_message_unref(reply);
        oro::runtime::bytes::Buffer data(buf.size());
        if (!buf.empty()) {
          memcpy(data.data(), buf.data(), buf.size());
        }
        oro::runtime::http::Headers hdr;
        hdr.set("content-type", "application/octet-stream");
        hdr.set("content-length", (uint64_t) data.size());
        cb(seq, JSON::Object {}, oro::runtime::QueuedResponse{ oro::runtime::crypto::rand64(), 0, data.shared(), data.size(), hdr });
      }

      bool callGatt (DBusMessage* message, const oro::runtime::String& seq, const Bluetooth::Callback& cb) {
        DBusError error;
        dbus_error_init(&error);
        auto* reply = message ? dbus_connection_send_with_reply_and_block(conn, message, 4000, &error) : nullptr;
        if (message) dbus_message_unref(message);
        if (!reply) {
          const auto result = makeError("NetworkError", error.message ? error.message : "BlueZ GATT operation failed");
          dbus_error_free(&error);
          cb(seq, result, {});
          return false;
        }
        dbus_message_unref(reply);
        return true;
      }

      void characteristicWriteValue (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& serviceUuid, const oro::runtime::String& charUuid, const oro::runtime::bytes::Buffer& value, bool withoutResponse, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string svcPath;
        if (!findServicePath(devPath, serviceUuid, svcPath)) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string chrPath;
        if (!findCharPath(svcPath, charUuid, chrPath)) {
          cb(seq, makeError("NotFoundError", "Characteristic not found"), oro::runtime::QueuedResponse{});
          return;
        }
        transferWrite(seq, chrPath, "org.bluez.GattCharacteristic1", value, withoutResponse, cb);
      }

      void transferWrite (const String& seq, const String& path, const char* interface, const oro::runtime::bytes::Buffer& value, bool withoutResponse, const Bluetooth::Callback& cb) {
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", path.c_str(), interface, "WriteValue");
        if (!msg) { cb(seq, makeError("OperationError", "Allocation failed"), oro::runtime::QueuedResponse{}); return; }
        DBusMessageIter it;
        dbus_message_iter_init_append(msg, &it);
        // arg0: ay value
        DBusMessageIter barr;
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "y", &barr);
        for (size_t i = 0; i < value.size(); ++i) {
          unsigned char b = value.data()[i];
          dbus_message_iter_append_basic(&barr, DBUS_TYPE_BYTE, &b);
        }
        dbus_message_iter_close_container(&it, &barr);
        DBusMessageIter options;
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &options);
        if (String(interface) == "org.bluez.GattCharacteristic1") {
          DBusMessageIter entry, variant;
          const char* key = "type";
          const char* mode = withoutResponse ? "command" : "request";
          dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
          dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
          dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &variant);
          dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &mode);
          dbus_message_iter_close_container(&entry, &variant);
          dbus_message_iter_close_container(&options, &entry);
        }
        dbus_message_iter_close_container(&it, &options);
        if (!callGatt(msg, seq, cb)) return;
        cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
      }

      void characteristicStartNotifications (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& serviceUuid, const oro::runtime::String& charUuid, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string svcPath;
        if (!findServicePath(devPath, serviceUuid, svcPath)) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string chrPath;
        if (!findCharPath(svcPath, charUuid, chrPath)) {
          cb(seq, makeError("NotFoundError", "Characteristic not found"), oro::runtime::QueuedResponse{});
          return;
        }
        // StartNotify
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", chrPath.c_str(), "org.bluez.GattCharacteristic1", "StartNotify");
        if (!callGatt(msg, seq, cb)) return;
        notifyMap[chrPath] = std::make_tuple(std::string(deviceId), serviceUuid, charUuid);
        cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
      }

      void characteristicStopNotifications (const oro::runtime::String& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::String& serviceUuid, const oro::runtime::String& charUuid, const oro::runtime::core::Service::Callback cb) override {
        refreshObjects();
        const std::string devPath = devicePathFor(deviceId);
        if (devPath.empty()) {
          cb(seq, makeError("NotFoundError", "Device not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string svcPath;
        if (!findServicePath(devPath, serviceUuid, svcPath)) {
          cb(seq, makeError("NotFoundError", "Service not found"), oro::runtime::QueuedResponse{});
          return;
        }
        std::string chrPath;
        if (!findCharPath(svcPath, charUuid, chrPath)) {
          cb(seq, makeError("NotFoundError", "Characteristic not found"), oro::runtime::QueuedResponse{});
          return;
        }
        DBusMessage* msg = dbus_message_new_method_call("org.bluez", chrPath.c_str(), "org.bluez.GattCharacteristic1", "StopNotify");
        if (!callGatt(msg, seq, cb)) return;
        notifyMap.erase(chrPath);
        cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
      }

      void cancelRequest (const oro::runtime::String& seq, const oro::runtime::core::Service::Callback cb) override {
        cancelDiscoveryTimer();
        if (watched.empty()) stopDiscovery();
        cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
        if (choosing && pendingCb) {
          pendingCb(pendingSeq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
          choosing = false; pendingSeq.clear(); pendingCb = nullptr;
          seenDevices.clear();
        }
      }

      void setAdvertisementWatch (const String& address, bool enable, const Bluetooth::Callback cb) override {
        if (enable && !watched.contains(address)) {
          if (!ensureAdapter() || (watched.empty() && (!setDiscoveryFilter({}, true) || (!choosing && !startDiscovery())))) {
            return cb("", makeError("InvalidStateError", "Cannot start Bluetooth discovery"), {});
          }
          watched.insert(address);
        } else if (!enable && watched.erase(address) && watched.empty() && !choosing) {
          stopDiscovery();
        }
        cb("", JSON::Object::Entries{{"data", JSON::Object{}}}, {});
      }

      void attribute (const String& seq, const Bluetooth::AttributeRequest& req, const Bluetooth::Callback cb) override {
        using Action = Bluetooth::AttributeAction;
        refreshObjects();
        const auto device = devicePathFor(req.address);
        String parent;
        if (device.empty() || !findServicePath(device, req.service, parent)) return cb(seq, makeError("NotFoundError", "Service not found"), {});
        const bool includes = req.action == Action::IncludedServices;
        if (!includes) {
          String characteristic;
          if (!findCharPath(parent, req.characteristic, characteristic)) return cb(seq, makeError("NotFoundError", "Characteristic not found"), {});
          parent = characteristic;
        }
        g_autoptr(GError) error = nullptr;
        g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
        if (!bus) return cb(seq, makeError("NetworkError", error->message), {});
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
          "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 4000, nullptr, &error);
        if (!reply) return cb(seq, makeError("NetworkError", error->message), {});
        g_autoptr(GVariant) objects = g_variant_get_child_value(reply, 0);
        std::set<String> paths;
        if (includes) {
          g_autoptr(GVariant) interfaces = g_variant_lookup_value(objects, parent.c_str(), nullptr);
          g_autoptr(GVariant) props = interfaces ? g_variant_lookup_value(interfaces, "org.bluez.GattService1", nullptr) : nullptr;
          g_autoptr(GVariant) children = props ? g_variant_lookup_value(props, "Includes", G_VARIANT_TYPE("ao")) : nullptr;
          if (children) {
            GVariantIter iter;
            const char* path;
            g_variant_iter_init(&iter, children);
            while (g_variant_iter_next(&iter, "&o", &path)) paths.insert(path);
          }
        }
        GVariantIter iter;
        g_variant_iter_init(&iter, objects);
        const char* path;
        GVariant* interfaces;
        JSON::Array items;
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
          g_autoptr(GVariant) props = g_variant_lookup_value(interfaces, includes ? "org.bluez.GattService1" : "org.bluez.GattDescriptor1", nullptr);
          g_variant_unref(interfaces);
          const char* uuid;
          const char* owner;
          if (!props || !g_variant_lookup(props, "UUID", "&s", &uuid) ||
              !g_variant_lookup(props, includes ? "Device" : "Characteristic", "&o", &owner)) continue;
          if (includes ? (!paths.contains(path) || device != owner) : parent != owner) continue;
          const auto id = idForPath(uuid, path);
          if (req.action == Action::ReadDescriptor && req.descriptor == id) return transferRead(seq, path, "org.bluez.GattDescriptor1", cb);
          if (req.action == Action::WriteDescriptor && req.descriptor == id) return transferWrite(seq, path, "org.bluez.GattDescriptor1", req.value, false, cb);
          gboolean primary = false;
          if (includes) g_variant_lookup(props, "Primary", "b", &primary);
          items.push(JSON::Object::Entries{{"id", id}, {"primary", bool(primary)}});
        }
        if (!includes && req.action != Action::Descriptors) return cb(seq, makeError("NotFoundError", "Descriptor not found"), {});
        cb(seq, JSON::Object::Entries{{"data", items}}, {});
      }
  };
}

namespace oro::runtime::core::services {
  std::unique_ptr<Bluetooth::Backend> makeBluetoothBackend (Bluetooth& svc) {
    return std::unique_ptr<Bluetooth::Backend>(new LinuxBackend(svc));
  }

  bool oro_runtime_bluetooth_linux_link_anchor () {
    return true;
  }
}

#endif // linux && !android
