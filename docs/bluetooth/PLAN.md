# Web Bluetooth qualification

Use the [device-check application](../../test/fixtures/web-bluetooth/) for acceptance. It uses only HTML, JavaScript and project configuration. The public JavaScript and native paths under review are described in the [implementation status](STATUS.md).

## Desktop fixture

The Linux fixture exports a controllable BlueZ adapter and device. It publishes two primary battery services 250 ms after connection and signals `ServicesResolved`. An immediate `getPrimaryService()` after `await device.gatt.connect()` must succeed. The first service exposes two battery-level characteristics and the second exposes one. Each has its own value and supports both write modes and notifications. Launch a private bus in a terminal with the Oro SDK, Python D-Bus and PyGObject available.

```sh
cd test/fixtures/web-bluetooth
dbus-run-session -- sh -c '
  export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
  /usr/bin/python3 bluez-peripheral.py &
  peer=$!
  trap "kill $peer" EXIT
  oroc build --run .
'
```

The chooser should offer **Oro fixture** and **Search again**. The private bus also contains **Oro cached device**, a disconnected entry with the same service UUID and no advertisement. It should be absent from the chooser.

Choose **Oro fixture**. Read the initial value `2a`, enable notifications, then write `01 02` with response. Confirm both the notification and a subsequent read contain `01 02`. Repeat with a different value and a write without response. Stop notifications and verify another write changes the read value without adding a notification. Disconnect and reconnect. Reload the application, load the saved device, then forget it and verify enumeration is empty.

For iframe qualification, initiate the chooser inside a same-origin child. Check its displayed origin, subscribe in the child, and confirm receipt of a notification. On Android the parent must receive zero forwarded `bluetooth.frameevent` events. Remove the child and verify that its capability stops working.

To exercise the device-check app alongside an external site, run the following from the repository root with a built Oro SDK on `PATH`. The launcher configures the app's regular entry point with a loopback URL. The external page sends `Permissions-Policy: bluetooth=()`. The private BlueZ peripheral supplies a device for the native chooser.

```sh
dbus-run-session -- sh -c '
  export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
  /usr/bin/python3 test/fixtures/web-bluetooth/bluez-peripheral.py &
  peer=$!
  trap "kill $peer" EXIT
  node test/fixtures/web-bluetooth/delegation/host.mjs
'
```

In the packaged controls, choose **Oro fixture**, connect and read the battery level. The controls should display `Read 2a` while the external page reports Bluetooth unavailable or `SecurityError`. Select **Forget**, then **Load saved devices** to verify that the grant list is empty. Close the app to stop the example.

From the repository root, run the two-origin delegation check with a built desktop SDK on `PATH`. Use the system WebView supplied to downstream applications for release qualification. The two Chromium commands use Puppeteer and accept `PUPPETEER_EXECUTABLE_PATH` for an installed browser. `chromium-stock` uses the browser's default Bluetooth settings. `chromium` enables experimental Web Bluetooth features to check the expected policy decisions.

```sh
node test/fixtures/web-bluetooth/delegation/check.mjs oro
node test/fixtures/web-bluetooth/delegation/check.mjs chromium-stock
node test/fixtures/web-bluetooth/delegation/check.mjs chromium
```

The check calls `getDevices()` in the parent and inside real loopback frames. It covers the default policy, exact origins and ports, enforced and report-only response headers, redirects and nested frames. One URL serves an allowed document first and a denied document on the next load. Each frame must load and report its own result. The Oro mode also reads a packaged resource to verify that its configured `Permissions-Policy` header preserves both origins and ports. It compares the application's iframe allowlist against the origin of the document that reported. A missing API in the parent or an explicitly delegated frame makes the command exit with a failure. The check runs without a Bluetooth peripheral.

Repeat the same-origin check with a packaged iframe present in the initial HTML, an empty iframe and a `srcdoc` iframe. Start the app in a fresh process. Enumerate grants without importing a runtime module in the child. Change the frame’s policy to `bluetooth 'none'`, confirm `getAvailability()` returns false and `getDevices()` rejects with `SecurityError`, then restore the policy and repeat enumeration.

Select **Check duplicate UUIDs** with the battery service and battery level fields set. The check enumerates both services and all three characteristics, writes and reads distinct values, checks notification delivery after unsubscribing one sibling, and restores the original values.

Select **Choose and check extended GATT and advertisements** with the parent service and characteristic fields set for the fixture. The peripheral must advertise, include secondary service `7cad2a70-b5a9-42d3-aaab-d69f45091103` and expose two readable, writable descriptors with UUID `7cad2a70-b5a9-42d3-aaab-d69f45091104` on that service’s characteristic. The check waits for a device advertisement, aborts the watch, discovers the include, writes and reads each descriptor independently, restores both original values and checks that disconnect invalidates the descriptor.

The private peripheral exposes `computer.oro.BluetoothFixture` on the ObjectManager at `/`. After connecting, discover the battery services and their characteristics, then listen for service events on the device. Call `SetAttribute("service", true)`, `SetAttribute("characteristic", true)` and `SetAttribute("service", false)` on the fixture bus, waiting for the corresponding event after each call. Check that the removed service rejects discovery. The fixture’s `SetPowered(false)` and `SetPowered(true)` methods exercise availability changes without touching the host adapter. After registering a listener on Linux, call these methods back to back. Verify that the listener receives both `false` and `true` in order and that a final availability query returns `true`.

## Release acceptance

1. Run the registered Bluetooth checks in the desktop test harness with a rebuilt SDK. They cover document and grant rejection, filter normalization, characteristic properties and identity, notification delivery, binary writes, stale attributes, advertisement watch cancellation, included services and descriptor transfers.
2. Run the device-check application on Linux, macOS, Windows, Android and iOS with a known test peripheral. Set the service and characteristic fields to its UUIDs. Record the OS, SDK, peripheral, characteristic properties, payloads and results. Exercise chooser cancellation, permission denial, reconnect after peripheral power loss and revocation after restart.
3. Open two windows from the same application. Subscribe from both, close one window, then disable notifications in the remaining window. Check that the remaining subscription survives the first close and that the last unsubscribe stops delivery. Forget the device, open the chooser again and navigate the requesting window while it is open. On Linux, verify that the GTK chooser disappears and the new document enumerates zero devices.
4. For this release, verify the Nearby Devices permission flow on an Android 12 or newer device (API 31+) using a generated application. On Windows exercise paired and previously unpaired devices separately and record whether Windows exposes a GATT device interface. On Apple platforms exercise both notification and indication characteristics.

On each platform, run **Check duplicate UUIDs** against a peripheral with the same two-service, three-characteristic layout. Windows connection support for devices without an accessible GATT interface remains implementation work. Record physical-device outcomes separately from the synthetic Linux peripheral and compile checks.

For the peripheral power-loss check, subscribe and retain a reference to the characteristic before cutting power. Check that the app receives a disconnect event, the server reports `connected === false` and the old characteristic rejects reads. After the peripheral resumes advertising, connect using the saved device, rediscover the characteristic and resubscribe. Verify a read and a new notification, then confirm the old reference still rejects reads.

## Optional Android 11 compatibility check

On Android 11, record the WebView provider and version with `adb -s SERIAL shell dumpsys webviewupdate`, using the Android 11 device’s ADB serial. Start with a fresh install of the device-check app, Bluetooth and Location enabled, and a known test peripheral advertising. Tap **Choose device** and deny Location. The app should report `NotAllowedError` and **Load saved devices** should show zero devices. Tap **Choose device** again, allow Location while using the app, and cancel the chooser. Confirm the grant list is still empty. Then select the peripheral, perform a read and a write, and run **Choose and check extended GATT and advertisements** against the matching fixture. Record the permission results and physical radio transfers separately.
