#ifndef ORO_RUNTIME_CORE_SERVICES_BLUETOOTH_H
#define ORO_RUNTIME_CORE_SERVICES_BLUETOOTH_H

#include "../../core.hh"
#include <deque>
#include <optional>
#include <set>

namespace oro::runtime::core::services {
  using types::Atomic;
  using types::Function;
  using types::Map;
  using types::Mutex;
  using types::String;
  using types::UniquePointer;
  using types::Vector;

  class Bluetooth : public core::Service {
    public:
      using DeviceID = String;
      using ServiceID = String;
      using CharID = String;

      struct Client {
        uint64_t document;
        String origin;
        int window;
      };
      struct Grant {
        String id;
        String address;
        String name;
        std::set<String> services;
      };

      struct DataPattern {
        Vector<uint8_t> prefix;
        Vector<uint8_t> mask;
      };

      struct DeviceFilter {
        Vector<String> services;
        String name;
        bool hasName = false;
        String namePrefix;
        bool hasNamePrefix = false;
        Map<uint16_t, DataPattern> manufacturerData;
        Map<String, DataPattern> serviceData;
      };

      struct ParsedRequestDeviceOptions {
        enum class ServiceMatchMode {
          All,
          Any
        };

        bool acceptAllDevices = false;
        Vector<DeviceFilter> filters;
        Vector<DeviceFilter> exclusions;
        Vector<String> optionalServices;
        std::set<uint16_t> optionalManufacturers;
        ServiceMatchMode servicesMatch = ServiceMatchMode::All;
        int timeoutMs = -1;
      };

      enum class AttributeAction { IncludedServices, Descriptors, ReadDescriptor, WriteDescriptor };
      struct AttributeRequest {
        AttributeAction action;
        String address;
        String service;
        String characteristic;
        String descriptor;
        bytes::Buffer value;
      };
      struct Advertisement {
        String address;
        String name;
        Vector<String> services;
        Map<uint16_t, Vector<uint8_t>> manufacturer;
        Map<String, Vector<uint8_t>> serviceData;
        std::optional<int> rssi, txPower, appearance;
      };
      struct Backend {
        struct AvailabilityObserver {
          Client client;
          String id;
        };
        Mutex availabilityMutex;
        Map<uint64_t, AvailabilityObserver> availabilityObservers;
        void reportAvailability (Bluetooth&, bool available);
        virtual bool setAvailabilityEventsEnabled (bool enabled) { return false; }
        virtual ~Backend() = default;
        virtual void getAvailability(const String& seq, const core::Service::Callback cb) const = 0;
        virtual void requestDevice(const String& seq, const JSON::Any& options, const core::Service::Callback cb) = 0;
        virtual void gattConnect(const String& seq, const DeviceID& deviceId, const core::Service::Callback cb) = 0;
        virtual void gattDisconnect(const String& seq, const DeviceID& deviceId, const core::Service::Callback cb) = 0;
        virtual void gattGetPrimaryServices(const String& seq, const DeviceID& deviceId, const String& service, const core::Service::Callback cb) = 0;
        virtual void serviceGetCharacteristics(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const core::Service::Callback cb) = 0;
        virtual void characteristicReadValue(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const core::Service::Callback cb) = 0;
        virtual void characteristicWriteValue(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const bytes::Buffer& value, bool withoutResponse, const core::Service::Callback cb) = 0;
        virtual void characteristicStartNotifications(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const core::Service::Callback cb) = 0;
        virtual void characteristicStopNotifications(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const core::Service::Callback cb) = 0;
        virtual void cancelRequest(const String& seq, const core::Service::Callback cb) = 0;
        virtual void setAdvertisementWatch(const String& address, bool enable, const Callback cb) = 0;
        virtual void attribute(const String& seq, const AttributeRequest& request, const Callback cb) = 0;
      };

      Bluetooth (const Options& options)
        : core::Service(options) {}
      ~Bluetooth () override { queue.destroy(); }

      // Backend factory hook (platform TU may provide an implementation)
      UniquePointer<Backend> backend;

      void getAvailability(const String& seq, const Callback cb);
      void observeAvailability (const Client&, const String& id, bool observe, Callback);
      void removeAvailabilityObserver (uint64_t document);
      void requestDevice (const Client&, const String&, const JSON::Any&, Callback);
      JSON::Array grantedDevices (const Client&, const ParsedRequestDeviceOptions* = nullptr, const std::optional<String>& deviceId = {});
      std::optional<Grant> getGrant (const Client&, const String&);
      bool forget (const Client&, const String&);
      void disconnectClient (uint64_t document);
      static String grantStorageScope (const String& origin);
      void chooserStarted (const String& sequence);
      void discovered (const String& sequence, const Advertisement&);
      void disconnected (const String& address);
      void servicesChanged (const String& address);
      static bool blocked (const String& uuid, bool writing = false);

      // GATT server
      void gattConnect(const String& seq, const DeviceID& deviceId, const Callback cb);
      void gattDisconnect(const String& seq, const DeviceID& deviceId, const Callback cb);
      void gattGetPrimaryServices(const String& seq, const DeviceID& deviceId, const String& service, const Callback cb);

      // Services / Characteristics
      void serviceGetCharacteristics(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb);
      void characteristicReadValue(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb);
      void characteristicWriteValue(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const bytes::Buffer& value, bool withoutResponse, const Callback cb);
      void characteristicStartNotifications(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb);
      void characteristicStopNotifications(const String& seq, const DeviceID& deviceId, const String& service, const String& characteristic, const Callback cb);

      // Chooser control
      void cancelRequest(const String& seq, const Callback cb);

      // Device helpers
      void watch (const Client&, const Grant&, bool enable, Callback);
      void advertisement (const Advertisement&);
      void watchEnded (const String& address);
      void attribute (const String&, const AttributeRequest&, Callback);

      static bool parseRequestDeviceOptions(
        const JSON::Any& options,
        ParsedRequestDeviceOptions& out,
        JSON::Object* error = nullptr,
        ParsedRequestDeviceOptions::ServiceMatchMode defaultMatchMode = ParsedRequestDeviceOptions::ServiceMatchMode::All
      );
      // Backend selectors pair the canonical UUID with a native identifier scoped to its parent.
      static String attributeId (const String& uuid, const String& instance);
      static String attributeUUID (const String& id);
      static String normalizeUUID(const String& uuid);
      static bool filterMatches(const DeviceFilter& filter, const String& name, const Vector<String>& services, const Map<uint16_t, Vector<uint8_t>>& manufacturerData, ParsedRequestDeviceOptions::ServiceMatchMode mode, const Map<String, Vector<uint8_t>>& serviceData);
      static bool anyFilterMatches(const ParsedRequestDeviceOptions& options, const String& name, const Vector<String>& services, const Map<uint16_t, Vector<uint8_t>>& manufacturerData, const Map<String, Vector<uint8_t>>& serviceData = {});

      void connect (const Client&, const Grant&, Callback);
      void disconnect (const Client&, const Grant&, Callback);
      using AttributeOperation = Function<void(Callback, Function<bool()>)>;
      void runAttribute (const Client&, const Grant&, AttributeOperation, Callback);
      bool isConnected (const Client&, const Grant&);
      void notifications (const Client&, const Grant&, const String& service, const String& characteristic, bool enable, Callback);
      void notifyCharacteristicValue (const DeviceID&, const ServiceID&, const CharID&, const bytes::Buffer&);
      void releaseGrant (const Client&, const Grant&);

    private:
      struct Candidate {
        String id;
        String address;
        Advertisement advertisement;
      };
      struct Scan {
        Client client;
        String seq;
        String key;
        JSON::Any options;
        Callback callback;
        std::set<String> services;
        Map<String, Candidate> candidates;
        bool presenting = false;
      };
      Mutex accessMutex;
      std::deque<Scan> waiting;
      std::optional<Scan> activeScan;
      struct StoredGrant : Grant {
        Advertisement advertisement;
        std::set<uint16_t> manufacturers;
        struct Watch { Client client; uint64_t token; };
        Map<uint64_t, Watch> watchers;
      };
      Map<String, Map<String, StoredGrant>> grants;
      bool loadGrants (const String& origin);
      bool saveGrant (const Client&, const Candidate&, const std::set<String>&, const std::set<uint16_t>&, Grant&);
      void stopUnusedWatch (const String& address);
      void dispatchBackend (Function<void()> work);
      void nextScan ();
      void presentChooser (const String& key);
      void finishScan (const String& key, const JSON::Any& result);
      void settleScan (const String& key, const JSON::Any& result);
      struct Connection {
        Client client;
        Grant grant;
      };
      struct SubscriptionChange {
        Connection connection;
        bool enable;
        Callback callback;
      };
      struct Subscription {
        String address;
        String service;
        String characteristic;
        Map<uint64_t, Connection> subscribers;
        std::deque<SubscriptionChange> changes;
        bool pending = false;
        uint64_t generation = 0;
      };
      Map<String, Map<uint64_t, Connection>> connections;
      struct PendingAttribute {
        Connection owner;
        AttributeOperation run;
        Callback callback;
        uint64_t token;
      };
      Map<String, std::deque<PendingAttribute>> attributes;
      Map<String, uint64_t> operationTimers;
      void advanceAttribute (const String& address);
      void clearAttributes (const String& address);
      Map<String, uint64_t> connectTokens;
      Map<String, Subscription> subscriptions;
      Map<String, Vector<std::pair<Connection, Callback>>> connecting;
      void advanceSubscription (const String& key);
      void clearSubscriptions (const String& address);
      void emitEvent (const Connection&, const String& name, JSON::Object detail);
  };
}
#endif
