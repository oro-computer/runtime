import { test } from 'oro:test'
import { Bluetooth, BluetoothUUID } from 'oro:internal/bluetooth-web'
import { bluetoothContainerAllowsOrigin } from 'oro:internal/bluetooth-document'
import { withPeripheral } from './transport.js'

test('Bluetooth container policy compares the declared and committed origins', t => {
  const element = document.createElement('iframe')
  const child = 'https://peripheral.example'
  const redirect = 'https://redirect.example'
  element.src = child + '/initial'
  const allows = origin => bluetoothContainerAllowsOrigin(element, origin)
  t.ok(allows(globalThis.origin), 'the default policy includes the embedding origin')
  t.notOk(allows(child), 'a foreign origin needs a Bluetooth directive')
  element.allow = 'bluetooth'
  t.ok(allows(child), 'a bare directive delegates to the declared source')
  t.notOk(allows(redirect), 'the declared source does not follow a cross-origin redirect')
  element.allow = "bluetooth 'SrC' 'SELF'"
  t.ok(allows(child) && allows(globalThis.origin), 'keywords match ASCII case-insensitively')
  element.allow = 'bluetooth https://REDIRECT.example:443/'
  t.ok(allows(redirect), 'an explicit origin uses canonical host and port')
  t.notOk(allows(redirect + ':8443'), 'the non-default port has a distinct origin')
  element.allow = "bluetooth 'none'; bluetooth *"
  t.notOk(allows(child), 'the first declaration for Bluetooth takes precedence')
  element.allow = 'bluetooth https://user@peripheral.example blob:https://redirect.example/id'
  t.notOk(allows(child) || allows(redirect), 'credentials and blob URL entries do not delegate')
  element.allow = 'bluetooth\u00a0*'
  t.notOk(allows(child), 'non-ASCII whitespace does not delimit an allowlist')
  element.allow = 'bluetooth *'
  t.ok(allows(child), 'a wildcard includes a foreign tuple origin')
  t.notOk(allows('null'), 'an opaque document cannot receive a Bluetooth session')
  element.setAttribute('sandbox', 'allow-scripts')
  t.notOk(allows(child), 'the sandboxed origin restriction applies to wildcard delegation')
  element.removeAttribute('sandbox')
  element.srcdoc = '<title>Inherited</title>'
  element.allow = "bluetooth 'src'"
  t.ok(allows(globalThis.origin) && !allows(child), 'srcdoc inherits the embedding origin even with a src attribute')
})

test('Bluetooth revokes a session when a new base URL changes the delegated origin', async t => {
  if (!(navigator.bluetooth instanceof Bluetooth)) return t.pass('engine supplies Web Bluetooth')
  const { request } = await import('oro:ipc')
  const { get } = await import('oro:internal/globals')
  const queue = get('RuntimeQueuedResponses')
  const execution = get('RuntimeExecution')
  const ready = get('RuntimeReadyPromise')
  const parent = document.createElement('iframe')
  const loaded = new Promise(resolve => parent.addEventListener('load', resolve, { once: true }))
  parent.srcdoc = '<!doctype html><title>Bluetooth frame owner</title>'
  document.body.append(parent)
  try {
    await loaded
    const owner = parent.contentDocument
    const base = owner.createElement('base')
    base.href = window.location.href
    owner.head.append(base)
    const child = owner.createElement('iframe')
    child.allow = 'bluetooth'
    child.src = new URL('./frame.html', import.meta.url).pathname
    owner.body.append(child)
    for (let i = 0; i < 240 && !child.contentWindow.bluetoothDocumentForTest; ++i) {
      await new Promise(resolve => setTimeout(resolve, 25))
    }
    const committed = child.contentDocument
    const token = await child.contentWindow.bluetoothDocumentForTest()
    t.ok(token, 'the declared same-origin source opens a session')
    base.href = 'https://delegation.example.invalid/'
    let revoked = false
    for (let i = 0; i < 80 && !revoked; ++i) {
      await new Promise(resolve => setTimeout(resolve, 25))
      revoked = (await request('bluetooth.getDevices', { document: token })).err?.name === 'SecurityError'
    }
    t.equal(child.contentDocument, committed, 'the original child document is still loaded')
    t.ok(revoked, 'changing the declared origin closes the native session')
  } finally {
    parent.remove()
  }
  t.equal(get('RuntimeQueuedResponses'), queue, 'removing a frame preserves the parent response queue')
  t.equal(get('RuntimeExecution'), execution, 'native callbacks retain the parent execution scope')
  t.equal(get('RuntimeReadyPromise'), ready, 'frame startup preserves the parent readiness promise')
})

test('Bluetooth validates requests before discovery', async t => {
  const bluetooth = new Bluetooth()
  await withPeripheral(async ({ activation, calls }) => {
    for (const options of [null, {}, { acceptAllDevices: true, filters: [] }, { filters: [{}] }, { filters: [{ services: ['unknown'] }] }]) {
      await t.rejects(bluetooth.requestDevice(options), e => e instanceof TypeError, 'invalid options reject')
    }
    activation.isActive = false
    await t.rejects(bluetooth.requestDevice({ acceptAllDevices: true }), e => e.name === 'SecurityError', 'requires user activation')
    t.equal(calls.length, 0, 'invalid requests never reach discovery')
  })
})

test('Bluetooth works in same-origin inherited documents', async t => {
  if (!(navigator.bluetooth instanceof Bluetooth)) return t.pass('engine supplies Web Bluetooth')
  const grants = (await navigator.bluetooth.getDevices()).map(device => device.id)
  for (const url of ['about:blank', 'about:srcdoc']) {
    const element = document.createElement('iframe')
    element.allow = "bluetooth 'self'"
    if (url === 'about:srcdoc') element.srcdoc = '<!doctype html><title>Inherited Bluetooth frame</title>'
    document.body.append(element)
    try {
      const child = element.contentWindow
      for (let i = 0; i < 200 && (child.document.URL !== url || !child.navigator.bluetooth); i++) {
        await new Promise(resolve => setTimeout(resolve, 25))
      }
      t.equal(child.document.URL, url, 'the inherited document committed')
      t.ok(child.navigator.bluetooth, 'the child has its own Bluetooth interface')
      t.ok(child.navigator.bluetooth !== navigator.bluetooth, 'the parent and child use separate Bluetooth objects')
      t.same(Array.from(await child.navigator.bluetooth.getDevices(), device => device.id), grants, 'reads its origin grants')
      element.allow = "bluetooth 'none'"
      t.equal(await child.navigator.bluetooth.getAvailability(), false, 'policy change disables access')
      await t.rejects(child.navigator.bluetooth.getDevices(), error => error.name === 'SecurityError', 'revoked frame cannot enumerate')
    } finally {
      element.remove()
    }
  }
})

test('Bluetooth filters, stable grants and revocation', async t => {
  const bluetooth = new Bluetooth()
  await withPeripheral(async ({ calls, service }) => {
    t.same(await bluetooth.getDevices(), [], 'starts without a grant')
    const device = await bluetooth.requestDevice({
      filters: [{ services: ['battery_service'], manufacturerData: [{ companyIdentifier: 1, dataPrefix: Uint8Array.of(1), mask: Uint8Array.of(240) }] }],
      exclusionFilters: [{ namePrefix: 'Other' }],
      optionalServices: [0x180d]
    })
    const params = calls.find(call => call.command === 'requestDevice').params
    const options = JSON.parse(params.options)
    t.equal(params.document, globalThis.__oroUSBDocument, 'includes the document identity')
    t.same(options.filters[0].services, [service], 'canonical service UUID')
    t.same(options.filters[0].manufacturerData[0].dataMask, [240], 'mask preserved')
    t.same(options.exclusionFilters, [{ namePrefix: 'Other' }], 'exclusions preserved')
    t.equal((await bluetooth.getDevices())[0], device, 'enumeration reuses the granted device')
    await device.forget()
    t.same(await bluetooth.getDevices(), [], 'revocation removes the device')
    t.equal(BluetoothUUID.getDescriptor('gatt.client_characteristic_configuration'), BluetoothUUID.canonicalUUID(0x2902), 'assigned descriptor name')
  })
})

test('native Bluetooth routes require a committed document and a saved grant', async t => {
  const { request } = await import('oro:ipc')
  const document = globalThis.__oroUSBDocument
  for (const route of ['bluetooth.getDevices', 'bluetooth.getdevices']) {
    const { data, err } = await request(route, { document })
    t.ifError(err, `the committed application document can call ${route}`)
    t.ok(Array.isArray(data?.devices), `${route} returns the document's grants`)
  }
  const invalid = await request('bluetooth.getDevices', { document: '' })
  t.equal(invalid.err?.name, 'SecurityError', 'enumeration rejects without document ownership')
  const ungranted = await request('bluetooth.gatt.connect', {
    document,
    deviceId: 'ungranted-device'
  })
  t.equal(ungranted.err?.name, 'SecurityError', 'connection requires a hardware grant')
})

test('Bluetooth scopes same-origin iframe sessions to the calling document', async t => {
  if (!(navigator.bluetooth instanceof Bluetooth)) return t.pass('engine supplies Web Bluetooth')
  const { request } = await import('oro:ipc')
  const frame = document.createElement('iframe')
  frame.src = new URL('./frame.html', import.meta.url)
  document.body.appendChild(frame)
  const sleep = () => new Promise(resolve => setTimeout(resolve, 25))
  try {
    const child = frame.contentWindow
    for (let i = 0; i < 240 && !(child.bluetoothDocumentForTest && child.navigator.bluetooth); ++i) await sleep()
    t.ok(child.navigator.bluetooth, 'packaged iframe receives the Bluetooth interface automatically')
    const token = await child.bluetoothDocumentForTest()
    t.ok(token && token !== globalThis.__oroUSBDocument, 'frame has its own capability')
    if (child.__oroBluetoothFrame) {
      const { data: session } = await request('bluetooth.openFrame', { document: globalThis.__oroUSBDocument })
      const register = () => new Promise((resolve, reject) => {
        const channel = child.__oroBluetoothFrame
        const timeout = setTimeout(() => {
          channel.removeEventListener('message', receive)
          reject(new Error('Missing WebView frame registration reply'))
        }, 5000)
        function receive (event) {
          const message = JSON.parse(event.data)
          if (message.challenge !== session.challenge) return
          clearTimeout(timeout)
          channel.removeEventListener('message', receive)
          resolve(message)
        }
        channel.addEventListener('message', receive)
        channel.postMessage(session.challenge)
      })
      let claimed
      try {
        t.ok(session.challenge && !session.token, 'owner gets a registration challenge')
        t.ok((await request('bluetooth.getDevices', { document: session.challenge })).err, 'challenge cannot read grants')
        claimed = await register()
        t.equal(claimed.id, session.id, 'child receives its session ID')
        t.ok(claimed.token && claimed.token !== session.challenge, 'child receives a separate device capability')
        t.ok(!(await register()).token, 'registration challenge is single-use')
      } finally {
        await request('bluetooth.closeFrame', { document: session.challenge })
      }
      t.ok((await request('bluetooth.getDevices', { document: claimed.token })).err, 'owner can revoke the claimed capability')
    }
    t.same(Array.from(await child.navigator.bluetooth.getDevices(), d => d.id),
      (await navigator.bluetooth.getDevices()).map(d => d.id), 'same origin shares saved grants')
    frame.allow = "bluetooth 'none'"
    t.equal(await child.navigator.bluetooth.getAvailability(), false, 'container policy disables availability')
    const permission = await child.navigator.permissions.query({ name: 'bluetooth' })
    t.ok(permission.state === 'denied' && !permission.devices.length, 'container policy denies permission')
    await t.rejects(child.navigator.bluetooth.getDevices(), e => e.name === 'SecurityError', 'disabled frame cannot enumerate grants')
    frame.remove()
    let rejected = false
    for (let i = 0; i < 40 && !rejected; ++i) {
      await sleep()
      rejected = (await request('bluetooth.getDevices', { document: token })).err?.name === 'SecurityError'
    }
    t.ok(rejected, 'native session is no longer usable')

    frame.removeAttribute('allow')
    document.body.appendChild(frame)
    for (let i = 0; i < 240 && !frame.contentWindow.bluetoothDocumentForTest; ++i) await sleep()
    const nextToken = await frame.contentWindow.bluetoothDocumentForTest()
    t.ok(nextToken !== token, 'new document receives a fresh session')
    const oldDocument = frame.contentDocument
    frame.src = new URL('./frame.html?next', import.meta.url)
    for (let i = 0; i < 240 && (frame.contentDocument === oldDocument || !frame.contentWindow.bluetoothDocumentForTest); ++i) await sleep()
    t.ok(frame.contentDocument !== oldDocument, 'frame navigation committed')
    let revoked = false
    for (let i = 0; i < 80 && !revoked; ++i) {
      await sleep()
      revoked = (await request('bluetooth.getDevices', { document: nextToken })).err?.name === 'SecurityError'
    }
    t.ok(revoked, 'frame navigation revokes the previous session')
    const lastToken = await frame.contentWindow.bluetoothDocumentForTest()
    frame.setAttribute('sandbox', 'allow-scripts')
    let sandboxed = false
    for (let i = 0; i < 80 && !sandboxed; ++i) {
      await sleep()
      sandboxed = (await request('bluetooth.getDevices', { document: lastToken })).err?.name === 'SecurityError'
    }
    t.ok(sandboxed, 'sandbox without allow-same-origin revokes the session')
  } finally {
    frame.remove()
  }
})
