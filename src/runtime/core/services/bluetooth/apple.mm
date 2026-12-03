#if defined(__APPLE__)
#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <objc/runtime.h>

#include "../../../platform/system.hh"
#include "../../../debug.hh"
#include "../bluetooth.hh"
#include "../../../bytes.hh"
#include "../../../app.hh"
#include "../../../http.hh"
#include "../../../string.hh"
#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

using oro::runtime::core::services::Bluetooth;
using oro::runtime::types::Map;
using oro::runtime::types::String;
using oro::runtime::types::Vector;
namespace JSON = oro::runtime::JSON;
namespace bytes = oro::runtime::bytes;

static NSString* instanceId (CBAttribute* attribute) {
  static char key;
  @synchronized (attribute) {
    NSString* identifier = objc_getAssociatedObject(attribute, &key);
    if (!identifier) {
      const auto id = Bluetooth::attributeId(attribute.UUID.UUIDString.UTF8String, NSUUID.UUID.UUIDString.UTF8String);
      identifier = [NSString stringWithUTF8String:id.c_str()];
      objc_setAssociatedObject(attribute, &key, identifier, OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    return identifier;
  }
}

static NSString* attributeKey (CBPeripheral* peripheral, CBAttribute* attribute) {
  return [NSString stringWithFormat:@"%@/%@", peripheral.identifier.UUIDString, instanceId(attribute)];
}

static CBService* findService (CBPeripheral* peripheral, const String& id) {
  NSMutableArray<CBService*>* pending = [NSMutableArray arrayWithArray:peripheral.services ?: @[]];
  NSMutableSet<CBService*>* seen = [NSMutableSet set];
  while (pending.count) {
    CBService* service = pending.lastObject;
    [pending removeLastObject];
    if ([seen containsObject:service]) continue;
    [seen addObject:service];
    if (id == instanceId(service).UTF8String) return service;
    if (service.includedServices) [pending addObjectsFromArray:service.includedServices];
  }
  return nil;
}

static CBCharacteristic* findCharacteristic (CBService* service, const String& id) {
  for (CBCharacteristic* characteristic in service.characteristics) {
    if (id == instanceId(characteristic).UTF8String) return characteristic;
  }
  return nil;
}

static NSString* attributeKey (CBPeripheral* peripheral, CBCharacteristic* characteristic) {
  return [NSString stringWithFormat:@"%@/%@/%@", peripheral.identifier.UUIDString,
    instanceId(characteristic.service), instanceId(characteristic)];
}

@interface OROBluetoothCentral : NSObject<CBCentralManagerDelegate, CBPeripheralDelegate>
@property (nonatomic, strong) CBCentralManager* central;
@property (nonatomic, assign) BOOL ready;
@property (nonatomic, assign) CBManagerState state;
@property (nonatomic, strong) NSMutableDictionary<NSString*, CBPeripheral*>* peripherals;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*)>* onConnect;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*)>* onDisconnect;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*, NSArray<CBService*>*)>* onServices;
@property (nonatomic, strong) NSMutableDictionary<NSString*, NSMutableDictionary<NSString*, void(^)(NSError*, NSArray<CBCharacteristic*>*)>*>* onCharacteristics;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*, NSData*)>* onRead;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*)>* onWrite;
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*)>* onNotifyState;
@property (nonatomic, copy) void (^onNotify)(NSString* deviceId, NSString* serviceId, NSString* charId, NSData* value);
@property (nonatomic, strong) NSMutableDictionary<NSString*, void(^)(NSError*)>* onAttribute;
@property (nonatomic, copy) void (^foundDevice)(CBPeripheral* peripheral, NSDictionary* adv, NSNumber* rssi);
@property (nonatomic, copy) void (^scanStopped)(void);
@property (nonatomic, strong) NSArray<CBUUID*>* filterServices;
@property (nonatomic, strong) NSString* filterName;
@property (nonatomic, strong) NSString* filterNamePrefix;
@property (nonatomic, copy) void (^onStateChange)(CBManagerState state);
@end

@implementation OROBluetoothCentral
- (id) init {
  self = [super init];
  if (self) {
    self.ready = NO;
    self.state = CBManagerStateUnknown;
    // Create central manager on main queue, we only query state here
    self.central = [[CBCentralManager alloc] initWithDelegate:self queue:dispatch_get_main_queue() options:nil];
    self.peripherals = [NSMutableDictionary new];
    self.onConnect = [NSMutableDictionary new];
    self.onDisconnect = [NSMutableDictionary new];
    self.onServices = [NSMutableDictionary new];
    self.onCharacteristics = [NSMutableDictionary new];
    self.onRead = [NSMutableDictionary new];
    self.onWrite = [NSMutableDictionary new];
    self.onAttribute = [NSMutableDictionary new];
    self.onNotifyState = [NSMutableDictionary new];
    self.filterServices = nil;
    self.filterName = nil;
    self.filterNamePrefix = nil;
  }
  return self;
}

- (void) centralManagerDidUpdateState:(CBCentralManager*)central {
  self.state = central.state;
  self.ready = YES;
  if (self.onStateChange) {
    self.onStateChange(self.state);
  }
}

- (void) centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral advertisementData:(NSDictionary<NSString *,id> *)advertisementData RSSI:(NSNumber *)RSSI {
  if (!peripheral || peripheral.identifier == nil) return;
  if (self.foundDevice) {
    self.foundDevice(peripheral, advertisementData, RSSI);
  }
}

- (void) centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral {
  NSString *key = peripheral.identifier.UUIDString;
  if (key && self.onConnect[key]) { auto cb = self.onConnect[key]; [self.onConnect removeObjectForKey:key]; cb(nil); }
}

- (void) centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
  NSString *key = peripheral.identifier.UUIDString;
  if (key && self.onConnect[key]) { auto cb = self.onConnect[key]; [self.onConnect removeObjectForKey:key]; cb(error ?: [NSError errorWithDomain:@"CoreBluetooth" code:-1 userInfo:nil]); }
}

- (void) peripheral:(CBPeripheral *)peripheral didModifyServices:(NSArray<CBService *> *)invalidatedServices {
  if (auto app = oro::runtime::app::App::sharedApplication()) {
    app->runtime.services.bluetooth.servicesChanged(String(peripheral.identifier.UUIDString.UTF8String));
  }
}

- (void) centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
  NSString *key = peripheral.identifier.UUIDString;
  if (key && self.onDisconnect[key]) { auto cb = self.onDisconnect[key]; [self.onDisconnect removeObjectForKey:key]; cb(error); }
  NSString* prefix = [key stringByAppendingString:@"/"];
  for (NSString* pending in self.onAttribute.allKeys) {
    if ([pending hasPrefix:prefix]) {
      auto callback = self.onAttribute[pending];
      [self.onAttribute removeObjectForKey:pending];
      callback(error ?: [NSError errorWithDomain:CBErrorDomain code:CBErrorPeripheralDisconnected userInfo:nil]);
    }
  }
  // Emit JS event for unexpected disconnects as well
  if (auto app = oro::runtime::app::App::sharedApplication()) {
    app->runtime.services.bluetooth.disconnected(String(key.UTF8String));
  }
}
@end

namespace {
  class AppleBackend final : public Bluetooth::Backend {
    OROBluetoothCentral* controller = nil;
    Bluetooth& svc;
    // pending requestDevice state
    bool scanning = false;
    std::set<String> watched;
    std::string pendingSeq;
    oro::runtime::core::Service::Callback pendingCb = nullptr;
    Bluetooth::ParsedRequestDeviceOptions requestFilters;
    std::unordered_set<std::string> seenPeripherals;
    std::shared_ptr<int> lifetime = std::make_shared<int>(0);
    mutable Vector<std::function<void(CBManagerState)>> stateWaiters;

    void whenReady (std::function<void(CBManagerState)> run) const {
      if (controller.ready) return run(controller.state);
      stateWaiters.push_back(std::move(run));
    }

  public:
    AppleBackend(Bluetooth& service) : svc(service) {
      controller = [OROBluetoothCentral new];
      controller.onNotify = ^(NSString* dev, NSString* serviceId, NSString* characteristic, NSData* value) {
        bytes::Buffer payload(value.length);
        if (value.length) memcpy(payload.data(), value.bytes, value.length);
        svc.notifyCharacteristicValue(dev.UTF8String, serviceId.UTF8String, characteristic.UTF8String, payload);
      };
      controller.foundDevice = ^(CBPeripheral* peripheral, NSDictionary* adv, NSNumber* rssi) {
        String deviceId = String([[peripheral.identifier UUIDString] UTF8String]);
        String deviceName = peripheral.name ? String([peripheral.name UTF8String]) : String("");
        NSString* advLocalName = adv[CBAdvertisementDataLocalNameKey];
        if (deviceName.size() == 0 && advLocalName) {
          deviceName = String([advLocalName UTF8String]);
        }

        Vector<String> services;
        NSArray<CBUUID*>* advServices = adv[CBAdvertisementDataServiceUUIDsKey];
        if (advServices) {
          for (CBUUID* uuid in advServices) {
            const char* suuid = [[uuid UUIDString] UTF8String];
            if (suuid) services.push_back(Bluetooth::normalizeUUID(String(suuid)));
          }
        }

        Map<uint16_t, Vector<uint8_t>> manufacturerData;
        NSData* manufacturer = adv[CBAdvertisementDataManufacturerDataKey];
        if (manufacturer && manufacturer.length >= 2) {
          const uint8_t* bytes = (const uint8_t*) manufacturer.bytes;
          uint16_t companyId = (uint16_t) bytes[0] | ((uint16_t) bytes[1] << 8);
          Vector<uint8_t> payload;
          if (manufacturer.length > 2) {
            payload.reserve(manufacturer.length - 2);
            for (NSUInteger i = 2; i < manufacturer.length; ++i) {
              payload.push_back(bytes[i]);
            }
          }
          manufacturerData[companyId] = payload;
        }

        Map<String, Vector<uint8_t>> serviceData;
        NSDictionary<CBUUID*, NSData*>* advertised = adv[CBAdvertisementDataServiceDataKey];
        for (CBUUID* key in advertised) {
          NSData* data = advertised[key];
          auto& bytes = serviceData[Bluetooth::normalizeUUID(key.UUIDString.UTF8String)];
          bytes.resize(data.length);
          if (data.length) [data getBytes:bytes.data() length:data.length];
        }
        if (watched.contains(deviceId)) {
          Bluetooth::Advertisement packet{deviceId, advLocalName ? advLocalName.UTF8String : "", services, manufacturerData, serviceData};
          if (rssi && rssi.intValue != 127) packet.rssi = rssi.intValue;
          NSNumber* power = adv[CBAdvertisementDataTxPowerLevelKey];
          if (power) packet.txPower = power.intValue;
          svc.advertisement(packet);
        }
        if (!scanning || !Bluetooth::anyFilterMatches(requestFilters, deviceName, services, manufacturerData, serviceData)) {
          return;
        }

        if (!seenPeripherals.insert(std::string(deviceId.c_str())).second) {
          return;
        }

        controller.peripherals[peripheral.identifier.UUIDString] = peripheral;
        svc.discovered(pendingSeq, {deviceId, deviceName, services, manufacturerData, serviceData});
      };
      __block std::optional<bool> previousAvailability;
      if (controller.ready) previousAvailability = controller.state == CBManagerStatePoweredOn;
      controller.onStateChange = ^(CBManagerState state) {
        const bool available = state == CBManagerStatePoweredOn;
        if (previousAvailability && *previousAvailability != available) reportAvailability(svc, available);
        previousAvailability = available;
        if (state != CBManagerStatePoweredOn) {
          for (const auto& address : watched) svc.watchEnded(address);
          watched.clear();
        }
        auto waiters = std::move(stateWaiters);
        stateWaiters.clear();
        for (const auto& run : waiters) run(state);
      };
    }
    ~AppleBackend() override {
      if (controller) {
        controller.onStateChange = nil;
        controller.onNotify = nil;
        controller.foundDevice = nil;
        controller.central.delegate = nil;
        [controller.central stopScan];
      }
    #if !__has_feature(objc_arc)
      [controller release];
    #endif
      controller = nil;
    }

    bool setAvailabilityEventsEnabled (bool) override { return true; }

    void getAvailability(const std::string& seqArg, const oro::runtime::core::Service::Callback cb) const override {
      const auto seq = seqArg;
      const auto runtime = svc.context.getRuntime();
      const bool allowed = runtime ? runtime->hasPermission("bluetooth") : true;
      whenReady([seq, cb, allowed](CBManagerState state) {
        cb(seq, JSON::Object::Entries{{"data", JSON::Object::Entries{{"available", allowed && state == CBManagerStatePoweredOn}}}}, {});
      });
    }

    void requestDevice(const std::string& seqArg, const JSON::Any& options, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      if (!svc.context.getRuntime()->hasPermission("bluetooth")) {
        JSON::Object json = JSON::Object::Entries {{
          "err", JSON::Object::Entries {{
            {"type", "NotAllowedError"},
            {"message", "Bluetooth permission is disabled by runtime configuration"}
          }}
        }};
        cb(seq, json, oro::runtime::QueuedResponse{});
        return;
      }

      // Validate central state
      if (!controller.ready) {
        pendingSeq = seq;
        whenReady([this, seq, options, cb](CBManagerState) {
          if (pendingSeq == seq) requestDevice(seq, options, cb);
        });
        return;
      }
      if (controller.state != CBManagerStatePoweredOn) {
        JSON::Object json = JSON::Object::Entries {{
          "err", JSON::Object::Entries {{
            {"type", "NotSupportedError"},
            {"message", "Bluetooth is not powered on"}
          }}
        }};
        cb(seq, json, oro::runtime::QueuedResponse{});
        return;
      }

      // Parse options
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
      Bluetooth::ParsedRequestDeviceOptions parsed;
      if (!Bluetooth::parseRequestDeviceOptions(options, parsed, &error, matchMode)) {
        cb(seq, JSON::Object::Entries {{"err", error}}, oro::runtime::QueuedResponse{});
        return;
      }

      requestFilters = parsed;
      seenPeripherals.clear();

      NSMutableArray<CBUUID*>* uuids = [NSMutableArray new];
      std::unordered_set<std::string> seenServices;
      for (const auto& filter : requestFilters.filters) {
        for (const auto& svcId : filter.services) {
          std::string key = svcId.c_str();
          if (!seenServices.insert(key).second) continue;
          NSString* ns = [NSString stringWithUTF8String:key.c_str()];
          if (!ns) continue;
          CBUUID* uuid = [CBUUID UUIDWithString:ns];
          if (uuid) [uuids addObject:uuid];
        }
      }
      const bool allRequireService = std::all_of(requestFilters.filters.begin(), requestFilters.filters.end(),
        [](const auto& filter) { return !filter.services.empty(); });
      controller.filterServices = allRequireService && uuids.count ? uuids : nil;
      controller.filterName = nil;
      controller.filterNamePrefix = nil;

      // Keep the native device list until selection or cancellation.
      scanning = true;
      pendingSeq = seq;
      pendingCb = cb;

      int timeoutMs = requestFilters.timeoutMs;
      if (timeoutMs <= 0) {
        if (auto runtime = svc.context.getRuntime()) {
          const auto& cfg = runtime->userConfig;
          if (cfg.contains("web_bluetooth_timeout_ms")) {
            try {
              timeoutMs = std::stoi(cfg.at("web_bluetooth_timeout_ms"));
            } catch (...) {
              timeoutMs = -1;
            }
          }
        }
      }
      if (timeoutMs <= 0) timeoutMs = 12000; // default 12 seconds


      svc.chooserStarted(seq);

      const std::weak_ptr<int> alive = lifetime;
      dispatch_async(dispatch_get_main_queue(), ^{
        if (alive.expired()) return;
        updateScan();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) timeoutMs * 1000000LL), dispatch_get_main_queue(), ^{
          if (!alive.expired() && scanning && pendingSeq == seq) {
            scanning = false;
            updateScan();
            JSON::Object json = JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotFoundError"}, {"message", "No device chosen"}}}};
            if (pendingCb) pendingCb(seq, json, oro::runtime::QueuedResponse{});
            pendingSeq.clear(); pendingCb = nullptr;
          }
        });
      });
    }

    // chooseDevice: finalize the pending request with the selected device id

    void cancelRequest(const std::string& seqArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      if (!scanning) pendingSeq.clear();
      if (!scanning) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type","AbortError"},{"message","Cancelled"}}}}, oro::runtime::QueuedResponse{}); return; }
      scanning = false;
      seenPeripherals.clear();
      updateScan();
      cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type","AbortError"},{"message","Cancelled"}}}}, oro::runtime::QueuedResponse{});
      if (!pendingSeq.empty() && pendingCb) {
        pendingCb(pendingSeq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type","AbortError"},{"message","Cancelled"}}}}, oro::runtime::QueuedResponse{});
        pendingSeq.clear(); pendingCb = nullptr;
      }
    }

    void updateScan () {
      if (!watched.empty() || scanning) {
        [controller.central scanForPeripheralsWithServices:(watched.empty() ? controller.filterServices : nil)
          options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @(!watched.empty())}];
      } else {
        [controller.central stopScan];
      }
    }

    void setAdvertisementWatch (const String& address, bool enable, const Bluetooth::Callback cb) override {
      if (enable && !controller.ready) {
        watched.insert(address);
        return whenReady([this, address, cb](CBManagerState) {
          if (watched.contains(address)) return setAdvertisementWatch(address, true, cb);
          cb("", JSON::Object::Entries{{"err", JSON::Object::Entries{{"type","AbortError"},{"message","Advertisement watch ended"}}}}, {});
        });
      }
      if (enable && controller.state != CBManagerStatePoweredOn) {
        return cb("", JSON::Object::Entries{{"err", JSON::Object::Entries{{"type","InvalidStateError"},{"message","Bluetooth is unavailable"}}}}, {});
      }
      if (enable) watched.insert(address);
      else watched.erase(address);
      updateScan();
      cb("", JSON::Object::Entries{{"data", JSON::Object{}}}, {});
    }

    void attribute (const String& sequence, const Bluetooth::AttributeRequest& request, const Bluetooth::Callback cb) override {
      using Action = Bluetooth::AttributeAction;
      const auto seq = sequence;
      const auto req = request;
      auto fail = [seq, cb](const char* type, const char* message) {
        cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"type",type},{"message",message}}}}, {});
      };
      CBPeripheral* peripheral = controller.peripherals[@(req.address.c_str())];
      auto service = findService(peripheral, req.service);
      if (!service) return fail("NotFoundError", "Service not found");
      const bool includes = req.action == Action::IncludedServices;
      auto characteristic = findCharacteristic(service, req.characteristic);
      if (!includes && !characteristic) return fail("NotFoundError", "Characteristic not found");
      if (includes || req.action == Action::Descriptors) {
        auto finish = ^(NSError* error) {
          if (error) return fail("NetworkError", error.localizedDescription.UTF8String);
          JSON::Array entries;
          if (includes) {
            for (CBService* child in service.includedServices) {
              entries.push(JSON::Object::Entries{{"id", String(instanceId(child).UTF8String)}, {"primary", bool(child.isPrimary)}});
            }
          } else {
            for (CBDescriptor* child in characteristic.descriptors) {
              entries.push(JSON::Object::Entries{{"id", String(instanceId(child).UTF8String)}});
            }
          }
          cb(seq, JSON::Object::Entries{{"data", entries}}, {});
        };
        if (includes ? service.includedServices != nil : characteristic.descriptors != nil) return finish(nil);
        controller.onAttribute[attributeKey(peripheral, includes ? (CBAttribute*)service : (CBAttribute*)characteristic)] = finish;
        if (includes) [peripheral discoverIncludedServices:nil forService:service];
        else [peripheral discoverDescriptorsForCharacteristic:characteristic];
        return;
      }
      CBDescriptor* descriptor = nil;
      for (CBDescriptor* child in characteristic.descriptors) {
        if (req.descriptor == instanceId(child).UTF8String) { descriptor = child; break; }
      }
      if (!descriptor) return fail("NotFoundError", "Descriptor not found");
      const bool read = req.action == Action::ReadDescriptor;
      controller.onAttribute[attributeKey(peripheral, descriptor)] = ^(NSError* error) {
        if (error) return fail("NetworkError", error.localizedDescription.UTF8String);
        if (!read) return cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
        id value = descriptor.value;
        NSData* data = nil;
        if ([value isKindOfClass:[NSData class]]) data = value;
        else if ([value isKindOfClass:[NSString class]]) data = [value dataUsingEncoding:NSUTF8StringEncoding];
        else if ([value isKindOfClass:[NSNumber class]]) {
          uint16_t bits = CFSwapInt16HostToLittle([value unsignedShortValue]);
          data = [NSData dataWithBytes:&bits length:sizeof(bits)];
        }
        if (!data) return fail("NotSupportedError", "CoreBluetooth did not expose descriptor bytes");
        bytes::Buffer bytes(data.length);
        if (data.length) [data getBytes:bytes.data() length:data.length];
        oro::runtime::http::Headers headers;
        headers.set("content-type", "application/octet-stream");
        headers.set("content-length", static_cast<uint64_t>(bytes.size()));
        cb(seq, JSON::Object{}, {oro::runtime::crypto::rand64(), 0, bytes.shared(), bytes.size(), headers.str()});
      };
      if (read) [peripheral readValueForDescriptor:descriptor];
      else [peripheral writeValue:[NSData dataWithBytes:req.value.data() length:req.value.size()] forDescriptor:descriptor];
    }

    void gattConnect(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      NSString* keyIn = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[keyIn];
      if (!peripheral) {
        // Try retrieval by UUID (previously seen device)
        NSUUID* uuid = [[NSUUID alloc] initWithUUIDString:keyIn];
        if (uuid) {
          NSArray<CBPeripheral*>* found = [controller.central retrievePeripheralsWithIdentifiers:@[uuid]];
          if (found.count > 0) { peripheral = found.firstObject; controller.peripherals[keyIn] = peripheral; }
        }
      }
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not found"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }

      NSString* key = peripheral.identifier.UUIDString;
      controller.onConnect[key] = ^(NSError* error){
        if (error) {
          JSON::Object err = JSON::Object::Entries {{"type","NetworkError"},{"message", String([[error localizedDescription] UTF8String])}};
          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        } else {
          cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
        }
      };
      dispatch_async(dispatch_get_main_queue(), ^{ [controller.central connectPeripheral:peripheral options:nil]; });
    }
    void gattDisconnect(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      NSString* key = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[key];
      if (!peripheral) { cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{}); return; }
      controller.onDisconnect[key] = ^(NSError* error){ (void)error; cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{}); };
      dispatch_async(dispatch_get_main_queue(), ^{ [controller.central cancelPeripheralConnection:peripheral]; });
    }
    void gattGetPrimaryServices(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const std::string& serviceFilterUuidArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceFilterUuid = serviceFilterUuidArg;
      NSString* devKey = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[devKey];
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not connected"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      peripheral.delegate = controller;
      NSString* dev = peripheral.identifier.UUIDString;

      const bool hasFilter = !serviceFilterUuid.empty();
      String normalizedFilter;
      if (hasFilter) {
        normalizedFilter = Bluetooth::normalizeUUID(String(serviceFilterUuid.c_str()));
      }

      auto respondWithServices = ^(NSArray<CBService*>* services) {
        JSON::Array arr;
        for (CBService* svc in services) {
          String uuid = String([[svc.UUID UUIDString] UTF8String]);
          String normalized = Bluetooth::normalizeUUID(uuid);
          if (!svc.isPrimary || (!normalizedFilter.empty() && normalized != normalizedFilter)) {
            continue;
          }
          arr.push(String(instanceId(svc).UTF8String));
        }
        JSON::Object json = JSON::Object::Entries {{"data", JSON::Object::Entries {{"services", arr}}}};
        cb(seq, json, oro::runtime::QueuedResponse{});
      };

      NSArray<CBService*>* cached = peripheral.services;
      if (cached) {
        respondWithServices(cached);
        return;
      }

      controller.onServices[dev] = ^(NSError* error, NSArray<CBService*>* services){
        if (error) {
          JSON::Object err = JSON::Object::Entries {{"type","NetworkError"},{"message", String([[error localizedDescription] UTF8String])}};
          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        } else {
          respondWithServices(services);
        }
      };

      dispatch_async(dispatch_get_main_queue(), ^{ [peripheral discoverServices:nil]; });
    }
    void serviceGetCharacteristics(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const std::string& serviceUuidArg, const std::string&, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceUuid = serviceUuidArg;
      NSString* devKey = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[devKey];
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not connected"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      peripheral.delegate = controller;
      CBService* service = findService(peripheral, serviceUuid);
      if (!service) return cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
        {"type", "NotFoundError"}, {"message", "Service not found"}
      }}}, {});
      auto respond = ^(NSError* error, NSArray<CBCharacteristic*>* list) {
        if (error) {
          JSON::Object err = JSON::Object::Entries {{"type","NetworkError"},{"message", String([[error localizedDescription] UTF8String])}};
          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        } else {
          JSON::Array arr;
          JSON::Object propsMap;
          for (CBCharacteristic* c in list) {
            String id(instanceId(c).UTF8String);
            arr.push(id);
            auto flags = (int) c.properties;
            const bool hasExtendedProperties = (flags & CBCharacteristicPropertyExtendedProperties) != 0;
            JSON::Object props = JSON::Object::Entries {{
              {"broadcast", (bool) (flags & CBCharacteristicPropertyBroadcast)},
              {"read", (bool) (flags & CBCharacteristicPropertyRead)},
              {"writeWithoutResponse", (bool) (flags & CBCharacteristicPropertyWriteWithoutResponse)},
              {"write", (bool) (flags & CBCharacteristicPropertyWrite)},
              {"notify", (bool) (flags & CBCharacteristicPropertyNotify)},
              {"indicate", (bool) (flags & CBCharacteristicPropertyIndicate)},
              {"authenticatedSignedWrites", (bool) (flags & CBCharacteristicPropertyAuthenticatedSignedWrites)},
              {"reliableWrite", hasExtendedProperties},
              {"writableAuxiliaries", hasExtendedProperties}
            }};
            propsMap.set(id, props);
          }
          cb(seq, JSON::Object::Entries {{"data", JSON::Object::Entries {{"characteristics", arr}, {"propertiesByCharacteristic", propsMap}}}}, oro::runtime::QueuedResponse{});
        }
      };
      if (service.characteristics) {
        respond(nil, service.characteristics);
        return;
      }
      NSString* dev = peripheral.identifier.UUIDString;
      if (!controller.onCharacteristics[dev]) controller.onCharacteristics[dev] = [NSMutableDictionary new];
      controller.onCharacteristics[dev][instanceId(service)] = respond;
      dispatch_async(dispatch_get_main_queue(), ^{ [peripheral discoverCharacteristics:nil forService:service]; });
    }
    void characteristicReadValue(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const std::string& serviceUuidArg, const std::string& charUuidArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceUuid = serviceUuidArg;
      const auto charUuid = charUuidArg;
      NSString* devKey = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[devKey];
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not connected"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      peripheral.delegate = controller;
      CBService* svc = findService(peripheral, serviceUuid);
      if (!svc) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Service not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      CBCharacteristic* chr = findCharacteristic(svc, charUuid);
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Characteristic not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      NSString* chrKey = attributeKey(peripheral, chr);
      controller.onRead[chrKey] = ^(NSError* error, NSData* data){
        if (error) {
          JSON::Object err = JSON::Object::Entries {{"type","OperationError"},{"message", String([[error localizedDescription] UTF8String])}};
          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        } else {
          size_t n = data.length;
          bytes::Buffer bd(n);
          if (n > 0) memcpy(bd.data(), data.bytes, n);
          oro::runtime::http::Headers hdr; hdr.set("content-type", "application/octet-stream"); hdr.set("content-length", (uint64_t)n);
          cb(seq, JSON::Object {}, oro::runtime::QueuedResponse{ oro::runtime::crypto::rand64(), 0, bd.shared(), bd.size(), hdr.str() });
        }
      };
      dispatch_async(dispatch_get_main_queue(), ^{ [peripheral readValueForCharacteristic:chr]; });
    }
    void characteristicWriteValue(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const std::string& serviceUuidArg, const std::string& charUuidArg, const bytes::Buffer& value, bool withoutResponse, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceUuid = serviceUuidArg;
      const auto charUuid = charUuidArg;
      NSString* devKey = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[devKey];
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not connected"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      peripheral.delegate = controller;
      CBService* svc = findService(peripheral, serviceUuid);
      if (!svc) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Service not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      CBCharacteristic* chr = findCharacteristic(svc, charUuid);
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Characteristic not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      NSData* data = [NSData dataWithBytes:value.data() length:value.size()];
      NSString* chrKey = attributeKey(peripheral, chr);
      if (withoutResponse) {
        dispatch_async(dispatch_get_main_queue(), ^{
          if (!(chr.properties & CBCharacteristicPropertyWriteWithoutResponse) ||
              !peripheral.canSendWriteWithoutResponse ||
              data.length > [peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse]) {
            cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"type", "NetworkError"}, {"message", "Peripheral cannot accept this write without response"}}}}, {});
            return;
          }
          [peripheral writeValue:data forCharacteristic:chr type:CBCharacteristicWriteWithoutResponse];
          cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
        });
        return;
      }
      controller.onWrite[chrKey] = ^(NSError* error){
        if (error) {
          JSON::Object err = JSON::Object::Entries {{"type","OperationError"},{"message", String([[error localizedDescription] UTF8String])}};
          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        } else {
          cb(seq, JSON::Object::Entries {{"data", JSON::Object {}}}, oro::runtime::QueuedResponse{});
        }
      };
      dispatch_async(dispatch_get_main_queue(), ^{ [peripheral writeValue:data forCharacteristic:chr type:CBCharacteristicWriteWithResponse]; });
    }
    void characteristicStartNotifications(const std::string& seqArg, const Bluetooth::DeviceID& deviceIdArg, const std::string& serviceUuidArg, const std::string& charUuidArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceUuid = serviceUuidArg;
      const auto charUuid = charUuidArg;
      NSString* devKey = [NSString stringWithUTF8String:deviceId.c_str()];
      CBPeripheral* peripheral = controller.peripherals[devKey];
      if (!peripheral) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Peripheral not connected"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      peripheral.delegate = controller;
      CBService* svc = findService(peripheral, serviceUuid);
      if (!svc) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Service not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      CBCharacteristic* chr = findCharacteristic(svc, charUuid);
      if (!chr) {
        JSON::Object err = JSON::Object::Entries {{"type","NotFoundError"},{"message","Characteristic not discovered"}};
        cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
        return;
      }
      changeNotify(peripheral, chr, YES, seq, cb);
    }

    void changeNotify (CBPeripheral* peripheral, CBCharacteristic* chr, BOOL enable,
      String seq, oro::runtime::core::Service::Callback cb) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (chr.isNotifying == enable) {
          cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
          return;
        }
        NSString* key = attributeKey(peripheral, chr);
        controller.onNotifyState[key] = ^(NSError* error) {
          if (error) cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
            {"type", "NetworkError"}, {"message", String(error.localizedDescription.UTF8String)}
          }}}, {});
          else cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
        };
        [peripheral setNotifyValue:enable forCharacteristic:chr];
      });
    }

    void characteristicStopNotifications(const String& seqArg, const Bluetooth::DeviceID& deviceIdArg, const String& serviceUuidArg,
      const String& charUuidArg, const oro::runtime::core::Service::Callback cb) override {
      const auto seq = seqArg;
      const auto deviceId = deviceIdArg;
      const auto serviceUuid = serviceUuidArg;
      const auto charUuid = charUuidArg;
      CBPeripheral* peripheral = controller.peripherals[@(deviceId.c_str())];
      auto chr = findCharacteristic(findService(peripheral, serviceUuid), charUuid);
      if (chr) return changeNotify(peripheral, chr, NO, seq, cb);
      cb(seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
    }
  };
}

namespace oro::runtime::core::services {
  std::unique_ptr<Bluetooth::Backend> makeBluetoothBackend(Bluetooth& svc) {
    return std::unique_ptr<Bluetooth::Backend>(new AppleBackend(svc));
  }
}

@implementation OROBluetoothCentral (PeripheralCallbacks)

- (void) finishAttribute:(CBAttribute*)attribute peripheral:(CBPeripheral*)peripheral error:(NSError*)error {
  NSString* key = attributeKey(peripheral, attribute);
  void (^callback)(NSError*) = self.onAttribute[key];
  if (callback) {
    [self.onAttribute removeObjectForKey:key];
    callback(error);
  }
}

- (void) peripheral:(CBPeripheral*)peripheral didDiscoverIncludedServicesForService:(CBService*)service error:(NSError*)error {
  [self finishAttribute:service peripheral:peripheral error:error];
}

- (void) peripheral:(CBPeripheral*)peripheral didDiscoverDescriptorsForCharacteristic:(CBCharacteristic*)characteristic error:(NSError*)error {
  [self finishAttribute:characteristic peripheral:peripheral error:error];
}

- (void) peripheral:(CBPeripheral*)peripheral didUpdateValueForDescriptor:(CBDescriptor*)descriptor error:(NSError*)error {
  [self finishAttribute:descriptor peripheral:peripheral error:error];
}

- (void) peripheral:(CBPeripheral*)peripheral didWriteValueForDescriptor:(CBDescriptor*)descriptor error:(NSError*)error {
  [self finishAttribute:descriptor peripheral:peripheral error:error];
}

- (void) peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
  NSString* dev = peripheral.identifier.UUIDString;
  void (^cb)(NSError*, NSArray<CBService*>*) = self.onServices[dev];
  if (cb) { [self.onServices removeObjectForKey:dev]; cb(error, peripheral.services); }
}

- (void) peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error {
  NSString* dev = peripheral.identifier.UUIDString;
  NSString* svc = instanceId(service);
  NSMutableDictionary* m = self.onCharacteristics[dev];
  void (^cb)(NSError*, NSArray<CBCharacteristic*>*) = m[svc];
  if (cb) { [m removeObjectForKey:svc]; cb(error, service.characteristics); }
}

- (void) peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error {
  NSString* dev = peripheral.identifier.UUIDString;
  NSString* chr = instanceId(characteristic);
  void (^cb)(NSError*, NSData*) = self.onRead[attributeKey(peripheral, characteristic)];
  if (cb) {
    [self.onRead removeObjectForKey:attributeKey(peripheral, characteristic)];
    cb(error, characteristic.value);
  }
  if (!error && self.onNotify) {
    NSString* svc = instanceId(characteristic.service);
    self.onNotify(dev, svc, chr, characteristic.value ?: [NSData data]);
  }
}

- (void) peripheral:(CBPeripheral*)peripheral didUpdateNotificationStateForCharacteristic:(CBCharacteristic*)chr error:(NSError*)error {
  NSString* key = attributeKey(peripheral, chr);
  void (^callback)(NSError*) = self.onNotifyState[key];
  if (callback) {
    [self.onNotifyState removeObjectForKey:key];
    callback(error);
  }
}

- (void) peripheral:(CBPeripheral *)peripheral didWriteValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error {
  NSString* chr = attributeKey(peripheral, characteristic);
  void (^cb)(NSError*) = self.onWrite[chr];
  if (cb) { [self.onWrite removeObjectForKey:chr]; cb(error); }
}

@end

#endif // __APPLE__
