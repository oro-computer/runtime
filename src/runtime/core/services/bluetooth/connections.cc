#include "../bluetooth.hh"
#include "../../../runtime.hh"

namespace oro::runtime::core::services {
  namespace {
    JSON::Object success () {
      return JSON::Object::Entries{{"data", JSON::Object{}}};
    }

    JSON::Object disconnectedError () {
      return JSON::Object::Entries{{"err", JSON::Object::Entries{
        {"type", "NetworkError"}, {"message", "Bluetooth device is disconnected"}
      }}};
    }
  }

  bool Bluetooth::isConnected (const Client& client, const Grant& grant) {
    const auto it = connections.find(grant.address);
    return it != connections.end() && it->second.contains(client.document);
  }

  void Bluetooth::runAttribute (const Client& client, const Grant& grant, AttributeOperation run, Callback callback) {
    auto& pending = attributes[grant.address];
    if (pending.size() >= 128) {
      return callback("", JSON::Object::Entries{{"err", JSON::Object::Entries{
        {"type", "InvalidStateError"}, {"message", "Too many pending GATT operations"}
      }}}, {});
    }
    pending.push_back({{client, grant}, std::move(run), std::move(callback), crypto::rand64()});
    if (pending.size() == 1) advanceAttribute(grant.address);
  }

  void Bluetooth::advanceAttribute (const String& address) {
    auto next = attributes.find(address);
    if (next == attributes.end()) return;
    if (next->second.empty()) {
      attributes.erase(next);
      return;
    }
    const auto operation = next->second.front();
    const auto finish = [this, address, token = operation.token](auto seq, auto result, auto body) {
      loop.dispatch([this, address, token, seq, result, body] {
        auto it = attributes.find(address);
        if (it == attributes.end() || it->second.empty() || it->second.front().token != token) return;
        const auto entry = std::move(it->second.front());
        it->second.pop_front();
        auto timer = operationTimers.extract(address);
        if (timer) services.timers.clearTimeout(timer.mapped());
        if (isConnected(entry.owner.client, entry.owner.grant) && getGrant(entry.owner.client, entry.owner.grant.id)) {
          entry.callback(seq, result, body);
        } else {
          entry.callback(seq, disconnectedError(), {});
        }
        advanceAttribute(address);
      });
    };
    if (!isConnected(operation.owner.client, operation.owner.grant) || !getGrant(operation.owner.client, operation.owner.grant.id)) {
      return finish("", disconnectedError(), QueuedResponse{});
    }
    operationTimers[address] = services.timers.setTimeout(30000, [this, address, token = operation.token] {
      auto it = attributes.find(address);
      if (it == attributes.end() || it->second.empty() || it->second.front().token != token) return;
      clearAttributes(address);
      gattDisconnect("", address, [](auto, auto, auto) {});
      disconnected(address);
    });
    operation.run(finish, [this, address, token = operation.token, owner = operation.owner] {
      const auto it = attributes.find(address);
      return it != attributes.end() && !it->second.empty() && it->second.front().token == token &&
        isConnected(owner.client, owner.grant) && getGrant(owner.client, owner.grant.id).has_value();
    });
  }

  void Bluetooth::clearAttributes (const String& address) {
    auto timer = operationTimers.extract(address);
    if (timer) services.timers.clearTimeout(timer.mapped());
    auto pending = attributes.extract(address);
    if (!pending) return;
    for (const auto& operation : pending.mapped()) operation.callback("", disconnectedError(), {});
  }

  void Bluetooth::connect (const Client& client, const Grant& grant, Callback cb) {
    if (isConnected(client, grant)) return cb("", success(), {});
    if (connections.contains(grant.address)) {
      connections.at(grant.address).emplace(client.document, Connection{client, grant});
      return cb("", success(), {});
    }
    const bool starting = !connecting.contains(grant.address);
    auto& pending = connecting[grant.address];
    pending.emplace_back(Connection{client, grant}, cb);
    if (!starting) return;
    const auto token = services.timers.setTimeout(30000, [this, address = grant.address] {
      if (!connecting.contains(address)) return;
      disconnected(address);
      gattDisconnect("", address, [](auto, auto, auto) {});
    });
    connectTokens[grant.address] = token;
    gattConnect("", grant.address, [this, address = grant.address, token](auto, auto result, auto) {
      loop.dispatch([this, address, token, result] {
        if (!connectTokens.contains(address) || connectTokens.at(address) != token) return;
        services.timers.clearTimeout(token);
        connectTokens.erase(address);
        auto batch = connecting.extract(address);
        if (!batch) return;
        for (const auto& [connection, cb] : batch.mapped()) {
          const auto& client = connection.client;
          const auto window = context.getRuntime()->windowManager.getWindow(client.window);
          if (!window || !window->bridge || window->bridge->hardwareOrigin(client.document) != client.origin ||
              !getGrant(client, connection.grant.id)) {
            cb("", disconnectedError(), {});
            continue;
          }
          if (result.isObject() && !result.template as<JSON::Object>().has("err")) {
            connections[address].insert_or_assign(client.document, connection);
          }
          cb("", result, {});
        }
        if (!connections.contains(address) && result.isObject() && !result.template as<JSON::Object>().has("err")) {
          gattDisconnect("", address, [](auto, auto, auto) {});
        }
      });
    });
  }

  void Bluetooth::emitEvent (const Connection& connection, const String& name, JSON::Object detail) {
    detail.set("deviceId", connection.grant.id);
    dispatcher.dispatch([this, client = connection.client, detail, name] {
      const auto window = context.getRuntime()->windowManager.getWindow(client.window);
      if (window && window->bridge) window->bridge->emitToDocument(client.document, name, detail);
    });
  }

  void Bluetooth::disconnect (const Client& client, const Grant& grant, Callback cb) {
    if (auto it = connecting.find(grant.address); it != connecting.end()) {
      auto& requests = it->second;
      std::erase_if(requests, [&](const auto& entry) {
        if (entry.first.client.document != client.document) return false;
        entry.second("", disconnectedError(), {});
        return true;
      });
    }
    if (!isConnected(client, grant)) return cb("", success(), {});
    auto& clients = connections.at(grant.address);
    const auto connection = clients.at(client.document);
    clients.erase(client.document);
    emitEvent(connection, "bluetooth.gattserverdisconnected", {});
    if (clients.empty()) {
      connections.erase(grant.address);
      clearAttributes(grant.address);
      clearSubscriptions(grant.address);
      return gattDisconnect("", grant.address, cb);
    }

    Vector<std::pair<String, String>> attributes;
    for (const auto& [key, subscription] : subscriptions) {
      if (subscription.address == grant.address) attributes.emplace_back(subscription.service, subscription.characteristic);
    }
    for (const auto& [service, characteristic] : attributes) {
      notifications(client, grant, service, characteristic, false, [](auto, auto, auto) {});
    }
    cb("", success(), {});
  }

  void Bluetooth::releaseGrant (const Client& client, const Grant& grant) {
    stopUnusedWatch(grant.address);
    const auto it = connections.find(grant.address);
    if (it == connections.end()) return;
    const auto clients = it->second;
    for (const auto& [document, entry] : clients) {
      if (entry.client.origin == client.origin) disconnect(entry.client, entry.grant, [](auto, auto, auto) {});
    }
  }

  void Bluetooth::servicesChanged (const String& address) {
    loop.dispatch([this, address] {
      const auto device = connections.find(address);
      if (device == connections.end()) return;
      for (const auto& [document, connection] : device->second) {
        emitEvent(connection, "bluetooth.serviceschanged", {});
      }
    });
  }

  void Bluetooth::disconnected (const String& address) {
    loop.dispatch([this, address] {
      auto timer = connectTokens.extract(address);
      if (timer) services.timers.clearTimeout(timer.mapped());
      clearAttributes(address);
      const auto batch = connecting.extract(address);
      if (batch) {
        for (const auto& [connection, cb] : batch.mapped()) cb("", disconnectedError(), {});
      }
      const auto clients = connections.extract(address);
      if (clients) {
        for (const auto& [document, connection] : clients.mapped()) {
          emitEvent(connection, "bluetooth.gattserverdisconnected", {});
        }
      }
      clearSubscriptions(address);
    });
  }

  void Bluetooth::clearSubscriptions (const String& address) {
    for (auto it = subscriptions.begin(); it != subscriptions.end();) {
      if (it->second.address != address) {
        ++it;
        continue;
      }
      auto pending = std::move(it->second.changes);
      it = subscriptions.erase(it);
      for (const auto& change : pending) change.callback("", disconnectedError(), {});
    }
  }

  void Bluetooth::notifications (const Client& client, const Grant& grant, const String& service, const String& characteristic, bool enable, Callback cb) {
    const auto key = grant.address + "|" + service + "|" + characteristic;
    auto& subscription = subscriptions[key];
    subscription.address = grant.address;
    subscription.service = service;
    subscription.characteristic = characteristic;
    subscription.changes.push_back({{client, grant}, enable, std::move(cb)});
    advanceSubscription(key);
  }

  void Bluetooth::advanceSubscription (const String& key) {
    auto it = subscriptions.find(key);
    if (it == subscriptions.end() || it->second.pending) return;
    auto& state = it->second;
    while (!state.changes.empty()) {
      auto change = state.changes.front();
      const auto document = change.connection.client.document;
      const bool subscribed = state.subscribers.contains(document);
      const bool nativeChange = change.enable ? state.subscribers.empty() : subscribed && state.subscribers.size() == 1;
      if (nativeChange) {
        state.pending = true;
        state.generation = crypto::rand64();
        const auto finish = [this, key, generation = state.generation](auto, auto result, auto) {
          loop.dispatch([this, key, generation, result] {
            auto it = subscriptions.find(key);
            if (it == subscriptions.end() || it->second.generation != generation) return;
            auto& state = it->second;
            auto change = state.changes.front();
            state.changes.pop_front();
            state.pending = false;
            if (result.isObject() && !result.template as<JSON::Object>().has("err")) {
              const auto document = change.connection.client.document;
              if (change.enable) state.subscribers[document] = change.connection;
              else state.subscribers.erase(document);
            }
            change.callback("", result, {});
            advanceSubscription(key);
          });
        };
        if (change.enable) characteristicStartNotifications("", state.address, state.service, state.characteristic, finish);
        else characteristicStopNotifications("", state.address, state.service, state.characteristic, finish);
        return;
      }
      if (change.enable) state.subscribers[document] = change.connection;
      else state.subscribers.erase(document);
      state.changes.pop_front();
      change.callback("", success(), {});
    }
    if (state.subscribers.empty()) subscriptions.erase(it);
  }

  void Bluetooth::notifyCharacteristicValue (const DeviceID& address, const ServiceID& service, const CharID& characteristic, const bytes::Buffer& value) {
    loop.dispatch([this, address, service, characteristic, value] {
      const auto it = subscriptions.find(address + "|" + service + "|" + characteristic);
      if (it == subscriptions.end()) return;
      const JSON::Object detail = JSON::Object::Entries{
        {"service", attributeUUID(service)}, {"characteristic", attributeUUID(characteristic)},
        {"serviceInstanceId", service}, {"characteristicInstanceId", characteristic},
        {"encoding", "base64"}, {"value", value.str(bytes::Buffer::Encoding::BASE64)}
      };
      for (const auto& [document, connection] : it->second.subscribers) {
        if (isConnected(connection.client, connection.grant) && getGrant(connection.client, connection.grant.id)) {
          emitEvent(connection, "bluetooth.characteristicvaluechanged", detail);
        }
      }
    });
  }
}
