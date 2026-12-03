import { test } from 'oro:test'
import { Bluetooth, BluetoothAdvertisingEvent } from 'oro:internal/bluetooth-web'
import { withPeripheral } from './transport.js'

test('Bluetooth reads and notifications update the selected characteristic', async t => {
  await withPeripheral(async ({ service, characteristic, calls }) => {
    const device = await new Bluetooth().requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const server = await device.gatt.connect()
    const primary = await server.getPrimaryService(service)
    const ch = await primary.getCharacteristic(characteristic)
    const read = await ch.readValue()
    t.equal(read.getUint8(0), 42, 'read returns the peripheral value')
    if (navigator.bluetooth instanceof Bluetooth) {
      await ch.startNotifications()
      let value
      ch.addEventListener('characteristicvaluechanged', () => { value = ch.value }, { once: true })
      globalThis.dispatchEvent(new CustomEvent('bluetooth.characteristicvaluechanged', {
        detail: { ...calls.find(call => call.command === 'characteristic.startNotifications').params, value: 'Bw==', encoding: 'base64' }
      }))
      t.equal(value?.getUint8(0), 7, 'notification reaches the discovered characteristic')
      await ch.stopNotifications()
    }
    await device.forget()
  })
})

test('advertisement watches expose granted data and honor abort', async t => {
  await withPeripheral(async ({ calls, service }) => {
    const device = await new Bluetooth().requestDevice({ acceptAllDevices: true, optionalServices: [service], optionalManufacturerData: [1] })
    const bytes = Uint8Array.of(0, 0x42, 0)
    const synthetic = new BluetoothAdvertisingEvent('advertisementreceived', {
      device,
      uuids: [0x180f],
      serviceData: [[0x180f, bytes.subarray(1, 2)]]
    })
    bytes.fill(0)
    t.equal(synthetic.uuids[0], service, 'advertised service UUID is canonical')
    t.equal(synthetic.serviceData.get(service).getUint8(0), 0x42, 'event retains a copy of the advertised view')
    t.equal(typeof synthetic.serviceData.set, 'undefined', 'service data map is read-only')
    const controller = new AbortController()
    t.equal(await device.watchAdvertisements({ signal: controller.signal }), undefined, 'watch resolves with undefined')
    await device.watchAdvertisements()
    t.equal(calls.filter(call => call.command === 'device.watchAdvertisements').length, 1, 'active watch reuses native scan')
    t.ok(device.watchingAdvertisements, 'watch is active')
    const received = []
    device.onadvertisementreceived = e => received.push(e)
    const detail = {
      deviceId: device.id,
      name: 'Thermometer',
      services: [service],
      rssi: -54,
      manufacturerData: [{ company: 1, data: '0203' }],
      serviceData: [{ uuid: service, data: '07' }]
    }
    if (navigator.bluetooth instanceof Bluetooth) {
      globalThis.dispatchEvent(new CustomEvent('bluetooth.advertisementreceived', { detail: { ...detail, deviceId: 'another-device' } }))
      globalThis.dispatchEvent(new CustomEvent('bluetooth.advertisementreceived', { detail }))
      t.ok(received.length === 1 && received[0].device === device && received[0].rssi === -54, 'event targets the watched device')
      t.equal(received[0].manufacturerData.get(1).getUint8(1), 3, 'manufacturer bytes decoded')
      t.equal(received[0].serviceData.get(service).getUint8(0), 7, 'service bytes decoded')
    }
    controller.abort()
    t.ok(!device.watchingAdvertisements, 'abort clears the watch immediately')
    await t.rejects(device.watchAdvertisements({ signal: controller.signal }), e => e.name === 'AbortError', 'an aborted signal rejects')
    for (let i = 0; i < 50 && !calls.some(call => call.command === 'device.unwatchAdvertisements'); i++) {
      await new Promise(resolve => setTimeout(resolve, 10))
    }
    t.ok(calls.some(call => call.command === 'device.unwatchAdvertisements'), 'abort releases native watch')
    await device.forget()
  })
})

test('a read dispatches through the Bluetooth tree before resolving', async t => {
  await withPeripheral(async ({ service, radio }) => {
    const bluetooth = new Bluetooth()
    t.equal(bluetooth.referringDevice, null, 'normal application navigation has no referring device')
    const device = await bluetooth.requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const primary = await (await device.gatt.connect()).getPrimaryService(service)
    const ch = (await primary.getCharacteristics())[0]
    t.equal(ch.value, null, 'value is null until the first read or notification')
    const order = []
    let path
    bluetooth.addEventListener('characteristicvaluechanged', e => {
      order.push(e.currentTarget)
      path = e.composedPath()
    }, true)
    ch.oncharacteristicvaluechanged = e => order.push(e.target)
    primary.oncharacteristicvaluechanged = function () { order.push(this) }
    device.oncharacteristicvaluechanged = e => order.push(e.currentTarget)
    let readValue
    bluetooth.oncharacteristicvaluechanged = e => { readValue = e.target.value }
    const value = await ch.readValue()
    t.ok(order.length === 4 && order.every((v, i) => v === [bluetooth, ch, primary, device][i]), 'capture, target and bubble order')
    t.ok(path.length === 4 && path.every((v, i) => v === [ch, primary, device, bluetooth][i]), 'event path contains the public objects')
    t.equal(readValue, value, 'root saw the new value before readValue resolved')
    let reached = false
    primary.oncharacteristicvaluechanged = e => e.stopPropagation()
    device.oncharacteristicvaluechanged = () => { reached = true }
    await ch.readValue()
    t.equal(reached, false, 'stopping propagation skips device and root')
    const before = order.length
    radio.failRead = true
    await t.rejects(ch.readValue(), e => e.name === 'NetworkError', 'failed read rejects')
    t.equal(order.length, before, 'failed read emits no characteristic event')
    await device.forget()
  })
})

test('Bluetooth availability observation reports transitions', async t => {
  await withPeripheral(async ({ radio }) => {
    const bluetooth = new Bluetooth()
    const values = []
    bluetooth.onavailabilitychanged = e => values.push(e.value)
    await new Promise(resolve => setTimeout(resolve, 100))
    radio.available = false
    for (let i = 0; !values.length && i < 30; i++) await new Promise(resolve => setTimeout(resolve, 100))
    radio.available = true
    for (let i = 0; values.length < 2 && i < 30; i++) await new Promise(resolve => setTimeout(resolve, 100))
    bluetooth.onavailabilitychanged = null
    t.same(values, [false, true], 'only changed availability is dispatched')
  })
})

test('Bluetooth delivers rapid native availability changes to active listeners', async t => {
  const bluetooth = new Bluetooth()
  await withPeripheral(async ({ radio, calls }) => {
    radio.available = true
    radio.availabilityEvents = true
    const values = []
    bluetooth.onavailabilitychanged = event => values.push(event.value)
    try {
      for (let i = 0; !calls.some(call => call.command === 'getAvailability') && i < 50; ++i) {
        await new Promise(resolve => setTimeout(resolve, 20))
      }
      const { observer } = calls.find(call => call.command === 'observeAvailability').params
      const send = available => globalThis.dispatchEvent(new CustomEvent('bluetooth.availability', { detail: { available, observer } }))
      send(false)
      send(false)
      send(true)
      t.same(values, [false, true], 'each distinct native transition is delivered in order')
      bluetooth.onavailabilitychanged = null
      send(false)
      t.same(values, [false, true], 'the removed listener receives no further events')
    } finally {
      bluetooth.onavailabilitychanged = null
    }
  })
})

test('GATT discovery reconciles service changes by instance', async t => {
  await withPeripheral(async ({ service, radio }) => {
    const bluetooth = new Bluetooth()
    const device = await bluetooth.requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const server = await device.gatt.connect()
    const [first, second] = await server.getPrimaryServices()
    const [ch] = await first.getCharacteristics()
    const [other] = await second.getCharacteristics()
    const events = []
    const collect = e => events.push([e.type, e.target])
    device.onserviceadded = device.onservicechanged = device.onserviceremoved = collect
    try {
      radio.characteristicIds.shift()
      await first.getCharacteristics()
      await t.rejects(ch.readValue(), e => e.name === 'InvalidStateError', 'removed characteristic is invalid')
      radio.serviceIds.splice(1, 1, service + '#replacement')
      for (let i = 0; events.length < 3 && i < 40; i++) await new Promise(resolve => setTimeout(resolve, 100))
      const [same, added] = await server.getPrimaryServices()
      t.equal(same, first, 'unaffected service keeps identity')
      t.ok(events.some(([name, object]) => name === 'servicechanged' && object === first), 'changed service bubbles')
      t.ok(events.some(([name, object]) => name === 'serviceremoved' && object === second), 'removed instance bubbles')
      t.ok(events.some(([name, object]) => name === 'serviceadded' && object === added), 'added instance bubbles')
      await t.rejects(other.readValue(), e => e.name === 'InvalidStateError', 'removed service invalidates its children')
    } finally {
      device.onserviceadded = device.onservicechanged = device.onserviceremoved = null
      await device.forget()
    }
  })
})

test('Bluetooth permission results follow grants without opening a chooser', async t => {
  await withPeripheral(async ({ calls }) => {
    const bluetooth = navigator.bluetooth
    if (!(bluetooth instanceof Bluetooth)) return t.pass('engine supplies Web Bluetooth')
    const descriptor = { name: 'bluetooth', filters: [{ name: 'Thermometer' }] }
    const result = await navigator.permissions.query(descriptor)
    t.equal(result.state, 'prompt', 'initial permission is prompt')
    t.ok(Object.isFrozen(result.devices) && !result.devices.length, 'device snapshot is empty and frozen')
    const change = () => new Promise(resolve => result.addEventListener('change', resolve, { once: true }))
    let changed = change()
    const device = await bluetooth.requestDevice({ acceptAllDevices: true })
    await changed
    t.ok(result.state === 'granted' && result.devices[0] === device, 'grant updates the existing result with the same device')
    const missing = await navigator.permissions.query({ name: 'bluetooth', deviceId: 'other' })
    t.equal(missing.devices.length, 0, 'unmatched opaque ID')
    changed = change()
    await device.forget()
    await changed
    t.ok(result.state === 'prompt' && !result.devices.length, 'forget updates the result')
    t.equal(calls.filter(c => c.command === 'requestDevice').length, 1, 'only explicit selection invoked the chooser')
  })
})
