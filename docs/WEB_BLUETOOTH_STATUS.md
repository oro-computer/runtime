# Web Bluetooth in Oro

Oro provides a Web Bluetooth fallback for the committed application document and its policy-enabled same-origin frames, including packaged HTML, `about:blank` and `srcdoc`. An engine that already exposes Web Bluetooth keeps its own implementation. The Oro fallback uses a native device chooser, per-application device grants and the platform BLE central APIs.

The fallback covers GATT discovery and data transfer, advertisement watching, Bluetooth permission queries, availability and GATT events. The native chooser identifies the requesting origin. Android uses the WebView’s private message channel for frame authentication. When the WebView omits that channel in an initial empty document, its same-origin owner manages a separate session for the child. Normal application navigation reports `referringDevice` as `null`.

Cross-origin delegation is unsupported by the Oro fallback on the tested stock WebKitGTK and Android WebView. Applications using the fallback can call Web Bluetooth in the packaged document or an eligible same-origin iframe. Qualifying a new platform version for cross-origin use requires the stock WebView to enforce the child's Bluetooth policy itself or expose enough public information for Oro to enforce it for that document and its ancestors.

### Using Bluetooth alongside external content

The device-check app opens its packaged Bluetooth controls from its normal `index.html`. When the user clicks **Choose device**, the chooser identifies the app’s origin and the controls own the GATT connection. With no external URL configured, the controls fill the window. [App entry point](../test/fixtures/web-bluetooth/app/index.html)

To display a site beside the controls, set its URL and navigation allowlist in the device-check project's `oro.toml`. Replace the example origin with the site you embed.

```toml
[device_check]
external_url = "https://content.example/"

[webview.navigator]
policies_allowed = "https://content.example/*"
```

The app loads that site in a sandboxed sibling iframe with `allow="bluetooth 'none'"`. A third-party page that requires its own Bluetooth API still needs native cross-origin delegation. The loopback launcher exercises the same app with a local site. [Runnable example](../test/fixtures/web-bluetooth/delegation/host.mjs)

See the [implementation status](bluetooth/STATUS.md) for platform differences and the [qualification plan](bluetooth/PLAN.md) for the steps to verify a release.
