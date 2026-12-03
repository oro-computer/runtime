#include "tests.hh"

#include "src/runtime/core/state_manager.hh"
#include "src/runtime/core/services/bluetooth.hh"
#include "src/runtime/env.hh"
#include "src/runtime/filesystem.hh"
#include "src/runtime/crypto.hh"
#include "src/runtime/string.hh"

#include <algorithm>

namespace oro::Tests {
  void state_manager (Harness& t) {
    t.test("StateManager persists scoped origin values", [](auto t) {
      using namespace oro::runtime;

      const auto tempDir = oro::fs::temp_directory_path() /
        ("socket-state-manager-" + std::to_string(crypto::rand64()));

      oro::fs::remove_all(tempDir);
      env::set("ORO_STATE_DIR", tempDir.string());

      context::RuntimeContext context;
      core::StateManager manager(context);

      t.assert(manager.init(), "initializes sqlite-backed state store");
      const String scope = "https://example.test";

      t.assert(manager.putString(scope, "token", "value-1"), "stores first value");

      const auto hash = oro::runtime::string::toLowerCase(
        oro::runtime::crypto::sha1(scope)
      );
      const auto dbPath = tempDir / (hash + ".db");
      t.assert(oro::fs::exists(dbPath), "creates sqlite database per origin");

      auto value = manager.getString(scope, "token");
      t.assert(value.has_value(), "retrieves stored value");
      t.equals(value.value_or(""), "value-1", "value matches stored data");

      t.assert(manager.putString(scope, "token", "value-2"), "updates existing value");
      auto updated = manager.getString(scope, "token");
      t.equals(updated.value_or(""), "value-2", "update persists");

      t.assert(manager.putString(scope, "refresh", "value-3"), "stores second key");
      const auto keys = manager.listKeys(scope);
      t.equals(keys.size(), static_cast<size_t>(2), "lists scoped keys");
      t.assert(std::find(keys.begin(), keys.end(), "token") != keys.end(), "contains token key");
      t.assert(std::find(keys.begin(), keys.end(), "refresh") != keys.end(), "contains refresh key");

      const auto scopes = manager.listScopes();
      t.assert(std::find(scopes.begin(), scopes.end(), scope) != scopes.end(), "origin scope is recorded");

      t.assert(manager.remove(scope, "refresh"), "removes scoped key");
      t.assert(!manager.getString(scope, "refresh").has_value(), "removed key missing");

      t.assert(manager.clear(scope), "clears scoped keys");
      t.assert(!manager.getString(scope, "token").has_value(), "cleared key missing");

      using core::services::Bluetooth;
      const Vector<String> origins {
        "https://example.test", "https://example.test:8000", "https://example.test:8001",
        "http://example.test:8000", "https://[::1]:8000", "https://[::1]:8001"
      };
      t.equals(Bluetooth::grantStorageScope(origins.front()), "webbluetooth-https://example.test",
        "retains the existing Bluetooth grant scope for an application origin");
      for (const auto& origin : origins) {
        t.assert(manager.putString(Bluetooth::grantStorageScope(origin), "device", origin),
          "saves a Bluetooth grant for " + origin);
      }
      manager.shutdown();
      t.assert(manager.init(), "reopens the grant store");
      for (const auto& origin : origins) {
        t.equals(manager.getString(Bluetooth::grantStorageScope(origin), "device").value_or(""), origin,
          "restores only the Bluetooth grant for " + origin);
      }

      manager.shutdown();

      env::set("ORO_STATE_DIR", "");
      oro::fs::remove_all(tempDir);
    });

    t.test("StateManager rejects non-origin scopes", [](auto t) {
      using namespace oro::runtime;

      const auto tempDir = oro::fs::temp_directory_path() /
        ("socket-state-manager-invalid-" + std::to_string(crypto::rand64()));

      oro::fs::remove_all(tempDir);
      env::set("ORO_STATE_DIR", tempDir.string());

      context::RuntimeContext context;
      core::StateManager manager(context);

      t.assert(manager.init(), "initializes sqlite-backed state store");

      t.assert(!manager.putString("not-an-origin", "token", "value"), "rejects plain string scope");
      t.assert(!manager.getString("not-an-origin", "token").has_value(), "no value stored for invalid scope");

      manager.shutdown();

      env::set("ORO_STATE_DIR", "");
      oro::fs::remove_all(tempDir);
    });

  }
}
