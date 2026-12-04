#include "bluetooth_routes.hh"
#include "../bridge.hh"
#include "../runtime.hh"

namespace oro::runtime::ipc {
  using Bluetooth = core::services::Bluetooth;

  static Result::Err error (const Message& message, const String& name, const String& detail) {
    return Result::Err{message, JSON::Object::Entries{{"name", name}, {"type", name}, {"message", detail}}};
  }

  static bool validInstance (const String& id, const String& uuid) {
    if (id.empty()) return true;
    return !uuid.empty() && id.starts_with(uuid + "#") && id.size() > uuid.size() + 1 && id.size() <= 256 &&
      id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", uuid.size() + 1) == String::npos;
  }

  static void attributeRequest (
    const String& route, Bluetooth& service, const Bluetooth::Client& client, const Bluetooth::Grant& grant,
    const Message& message, const Bluetooth::Callback& complete, const Function<bool()>& current,
    const String& serviceId, const String& characteristicId
  ) {
    const auto fail = [&](const String& name, const String& detail) {
      complete(message.seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"name", name}, {"type", name}, {"message", detail}}}}, {});
    };
    const auto& seq = message.seq;
    const auto& address = grant.address;
    const auto uuid = Bluetooth::normalizeUUID(message.get("service"));
    const auto characteristic = Bluetooth::normalizeUUID(message.get("characteristic"));
    if ((!message.get("service").empty() && uuid.empty()) ||
        (!message.get("characteristic").empty() && characteristic.empty()) ||
        !validInstance(serviceId, uuid) || !validInstance(characteristicId, characteristic)) {
      return fail("TypeError", "Invalid Bluetooth attribute identifier");
    }
    using Action = Bluetooth::AttributeAction;
    const bool included = route == "service.getIncludedServices";
    const bool descriptors = route == "characteristic.getDescriptors";
    const bool descriptorRead = route == "descriptor.readValue";
    const bool descriptorWrite = route == "descriptor.writeValue";
    if (included || descriptors || descriptorRead || descriptorWrite) {
      const String filter = message.get(included ? "includedService" : "descriptor");
      const auto type = Bluetooth::normalizeUUID(filter);
      const auto descriptorId = message.get("descriptorInstanceId");
      if (serviceId.empty() || (!included && characteristicId.empty()) || (!filter.empty() && type.empty()) ||
          !validInstance(descriptorId, type) || ((descriptorRead || descriptorWrite) && descriptorId.empty())) {
        return fail("TypeError", "Invalid Bluetooth attribute selector");
      }
      if (!grant.services.contains(uuid) || Bluetooth::blocked(uuid) || Bluetooth::blocked(characteristic) ||
          Bluetooth::blocked(type, descriptorWrite) || (included && !type.empty() && !grant.services.contains(type))) {
        return fail("SecurityError", "Bluetooth attribute access was not granted");
      }
      if (!current()) return fail("NetworkError", "Bluetooth device is disconnected");
      if (message.buffer.size() > 512) return fail("InvalidModificationError", "Bluetooth values are limited to 512 bytes");
      Bluetooth::AttributeRequest request{
        included ? Action::IncludedServices : descriptors ? Action::Descriptors : descriptorRead ? Action::ReadDescriptor : Action::WriteDescriptor,
        address, serviceId, characteristicId, descriptorId, bytes::Buffer(message.buffer.size())
      };
      if (request.value.size()) memcpy(request.value.data(), message.buffer.data(), request.value.size());
      if (descriptorRead || descriptorWrite) return service.attribute(seq, request, complete);
      return service.attribute(seq, request, [=](auto seq, JSON::Any result, auto body) {
        if (!result.isObject() || !result.as<JSON::Object>().get("data").isArray()) return complete(seq, result, body);
        JSON::Array visible;
        for (const auto& item : result.as<JSON::Object>().get("data").as<JSON::Array>()) {
          const auto object = item.template as<JSON::Object>();
          const auto id = object.get("id").template as<JSON::String>().value();
          const auto uuid = Bluetooth::attributeUUID(id);
          if (!uuid.empty() && validInstance(id, uuid) && !Bluetooth::blocked(uuid) &&
              (type.empty() || type == uuid) && (!included || grant.services.contains(uuid))) {
            visible.push(JSON::Object::Entries{{"uuid", uuid}, {"id", id}, {"primary", object.get("primary")}});
          }
        }
        complete(seq, JSON::Object::Entries{{"data", visible}}, body);
      });
    }
    const bool write = route == "characteristic.writeValue";
    const bool services = route == "gatt.getPrimaryServices" || route == "gatt.getPrimaryService";
    const bool characteristics = route == "service.getCharacteristics" || route == "service.getCharacteristic";
    const bool single = route == "gatt.getPrimaryService" || route == "service.getCharacteristic";
    if (((!services || single || !uuid.empty()) && !grant.services.contains(uuid)) || Bluetooth::blocked(uuid) ||
        Bluetooth::blocked(characteristic, write)) {
      return fail("SecurityError", "Bluetooth attribute access was not granted");
    }
    if (!current()) return fail("NetworkError", "Bluetooth device is disconnected");
    if (!services && (!characteristics || single) && characteristic.empty()) {
      return fail("TypeError", "Characteristic UUID is required");
    }

    // UUID-only IPC calls select the first matching instance, as the singular Web APIs do.
    const bool resolveService = !services && serviceId.empty();
    const bool resolveCharacteristic = !services && !characteristics && characteristicId.empty();
    if (services || characteristics || resolveCharacteristic || resolveService) {
      const bool listServices = services || resolveService;
      const auto filter = [=, &service](auto seq, JSON::Any result, auto queued) {
        if (!result.isObject() || !result.as<JSON::Object>().get("data").isObject()) return complete(seq, result, queued);
        const auto data = result.as<JSON::Object>().get("data").as<JSON::Object>();
        const auto key = listServices ? "services" : "characteristics";
        const auto& entries = data.get(key);
        JSON::Array allowed, instanceIds;
        JSON::Object properties;
        const auto& flags = data.get("propertiesByCharacteristic");
        if (entries.isArray()) {
          for (const auto& entry : entries.as<JSON::Array>()) {
            const auto id = entry.template as<JSON::String>().value();
            const auto type = Bluetooth::attributeUUID(id);
            if (type.empty() || !validInstance(id, type) || Bluetooth::blocked(type) ||
                (listServices && !grant.services.contains(type))) continue;
            const auto& requested = listServices ? uuid : characteristic;
            const auto& instance = listServices ? serviceId : characteristicId;
            if ((!requested.empty() && requested != type) || (!instance.empty() && instance != id)) continue;
            allowed.push(type);
            instanceIds.push(id);
            if (flags.isObject() && flags.as<JSON::Object>().has(id)) {
              const auto& value = flags.as<JSON::Object>().get(id);
              if (!properties.has(type)) properties.set(type, value);
              properties.set(id, value);
            }
          }
        }
        if (resolveService || resolveCharacteristic || single) {
          if (instanceIds.size() == 0) {
            return complete(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
              {"type", "NotFoundError"}, {"message", listServices ? "Service not found" : "Characteristic not found"}
            }}}, {});
          }
          const auto id = instanceIds[0].as<JSON::String>().value();
          if (resolveService || resolveCharacteristic) {
            service.loop.dispatch([=, &service] {
              attributeRequest(route, service, client, grant, message, complete, current,
                resolveService ? id : serviceId, resolveService ? characteristicId : id);
            });
            return;
          }
          return complete(seq, JSON::Object::Entries{{"data", JSON::Object::Entries{
            {listServices ? "service" : "characteristic", allowed[0]}, {"instanceId", id}
          }}}, {});
        }
        JSON::Object visible = JSON::Object::Entries{{key, allowed}, {"instanceIds", instanceIds}};
        if (!listServices) visible.set("propertiesByCharacteristic", properties);
        complete(seq, JSON::Object::Entries{{"data", visible}}, queued);
      };
      if (listServices) return service.gattGetPrimaryServices(seq, address, uuid, filter);
      return service.serviceGetCharacteristics(seq, address, serviceId, characteristic, filter);
    }
    if (route == "characteristic.readValue") return service.characteristicReadValue(seq, address, serviceId, characteristicId, complete);
    if (write) {
      if (message.buffer.size() > 512) return fail("InvalidModificationError", "Characteristic values are limited to 512 bytes");
      bytes::Buffer payload(message.buffer.size());
      if (payload.size()) memcpy(payload.data(), message.buffer.data(), payload.size());
      return service.characteristicWriteValue(seq, address, serviceId, characteristicId, payload, message.get("writeWithoutResponse") == "true", complete);
    }
    service.notifications(client, grant, serviceId, characteristicId, route == "characteristic.startNotifications", complete);
  }

  static void bluetoothRequest (const String& route, const Message& message, Router* router, Router::ReplyCallback reply) {
    const auto owner = router->bridge.weak_from_this();
    auto* runtime = router->bridge.getRuntime();
    const auto document = router->bridge.bluetoothDocumentForToken(message.get("document"));
    const Bluetooth::Client client{document, router->bridge.hardwareOrigin(document), router->bridge.index};
    if (!runtime || client.origin.empty() || !runtime->hasPermission("bluetooth")) {
      if (route == "queryPermission") {
        return reply(Result::Data{message, JSON::Object::Entries{{"state", "denied"}, {"devices", JSON::Array{}}}});
      }
      return reply(error(message, "SecurityError", "Bluetooth requires an eligible application document"));
    }
    auto& service = runtime->services.bluetooth;
    service.loop.dispatch([owner, client, route, message, reply, &service] {
      const auto current = [owner, client] {
        const auto bridge = owner.lock();
        return bridge && bridge->hardwareOrigin(client.document) == client.origin && bridge->getRuntime()->hasPermission("bluetooth");
      };
      if (!current()) return reply(error(message, "AbortError", "Requesting document changed"));
      const auto complete = [current, message, reply](auto, JSON::Any json, auto queued) {
        if (!current()) return reply(error(message, "AbortError", "Requesting document changed"));
        reply(Result{message.seq, message, json, queued});
      };

      if (route == "observeAvailability" || route == "unobserveAvailability") {
        const auto id = message.get("observer");
        if (id.empty() || id.size() > 64) return reply(error(message, "TypeError", "Invalid Bluetooth observer ID"));
        return service.observeAvailability(client, id, route == "observeAvailability", complete);
      }
      if (route == "getAvailability") return service.getAvailability(message.seq, complete);
      if (route == "getDevices") {
        return reply(Result::Data{message, JSON::Object::Entries{{"devices", service.grantedDevices(client)}}});
      }
      if (route == "queryPermission") {
        Bluetooth::ParsedRequestDeviceOptions filters;
        std::optional<String> id;
        JSON::Object invalid;
        try {
          const auto descriptor = JSON::parse(message.get("options")).as<JSON::Object>();
          if (descriptor.has("deviceId")) id = descriptor.get("deviceId").as<JSON::String>().value();
          if (descriptor.has("filters")) {
            const auto& entries = descriptor.get("filters").as<JSON::Array>();
            if (entries.size() && !Bluetooth::parseRequestDeviceOptions(JSON::Object::Entries{{"filters", entries}}, filters, &invalid)) {
              return reply(Result::Err{message, invalid});
            }
          } else {
            filters.acceptAllDevices = true;
          }
        } catch (...) {
          return reply(error(message, "TypeError", "Invalid Bluetooth permission descriptor"));
        }
        return reply(Result::Data{message, JSON::Object::Entries{{"devices", service.grantedDevices(client, &filters, id)}}});
      }
      if (route == "requestDevice") {
        JSON::Any options;
        try {
          options = JSON::parse(message.get("options"));
        } catch (...) {
          return reply(error(message, "TypeError", "Invalid Bluetooth request options"));
        }
        return service.requestDevice(client, message.seq, options, complete);
      }
      const auto grant = service.getGrant(client, message.get("deviceId"));
      if (!grant) return reply(error(message, "SecurityError", "Bluetooth device access was not granted"));
      if (route == "device.forget") {
        if (!service.forget(client, grant->id)) return reply(error(message, "OperationError", "Could not revoke Bluetooth access"));
        service.releaseGrant(client, *grant);
        return reply(Result::Data{message, JSON::Object{}});
      }
      if (route == "device.watchAdvertisements" || route == "device.unwatchAdvertisements") {
        return service.watch(client, *grant, route == "device.watchAdvertisements", complete);
      }
      if (route == "gatt.connect") return service.connect(client, *grant, complete);
      if (route == "gatt.disconnect") return service.disconnect(client, *grant, complete);
      service.runAttribute(client, *grant, [&service, client, grant, route, message](auto done, auto currentOperation) {
        attributeRequest(route, service, client, *grant, message, done, currentOperation,
          message.get("serviceInstanceId"), message.get("characteristicInstanceId"));
      }, complete);
    });
  }

  static const std::set<String> deviceRoutes {
      "getAvailability", "observeAvailability", "unobserveAvailability",
      "getDevices", "queryPermission", "requestDevice",
      "device.watchAdvertisements", "device.unwatchAdvertisements", "device.forget", "service.getIncludedServices",
      "characteristic.getDescriptors", "descriptor.readValue", "descriptor.writeValue", "gatt.connect", "gatt.disconnect",
      "gatt.getPrimaryService", "gatt.getPrimaryServices", "service.getCharacteristic", "service.getCharacteristics",
      "characteristic.readValue", "characteristic.writeValue", "characteristic.startNotifications", "characteristic.stopNotifications"
  };

  bool isBluetoothDeviceRoute (const String& name) {
    return name.starts_with("bluetooth.") && deviceRoutes.contains(name.substr(10));
  }

  void mapBluetoothRoutes (Router& router) {
    router.map("bluetooth.openFrame", [](const Message message, Router* router, Router::ReplyCallback reply) {
      if (!router->bridge.getRuntime()) return reply(error(message, "SecurityError", "Bluetooth requires an eligible application document"));
      const auto frame = router->bridge.openBluetoothFrame(message.get("document"), message.get("ownerChannel") == "true");
      if (!frame.has("id")) return reply(error(message, "SecurityError", "Bluetooth frame unavailable"));
      reply(Result::Data{message, frame});
    });
    router.map("bluetooth.closeFrame", [](const Message message, Router* router, Router::ReplyCallback reply) {
      router->bridge.closeBluetoothFrame(message.get("document"));
      reply(Result::Data{message, JSON::Object{}});
    });
    // WebView2 normalizes the IPC hostname, so dispatch using the registered spelling.
    for (const auto& route : deviceRoutes) {
      router.map(String("bluetooth.") + route, [route](const Message message, Router* router, Router::ReplyCallback reply) {
        bluetoothRequest(route, message, router, std::move(reply));
      });
    }
  }
}
