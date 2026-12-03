import { test } from 'oro:test'
import { Bluetooth } from 'oro:internal/bluetooth-web'
import { withPeripheral } from './transport.js'

test('Bluetooth preserves attribute identity, properties and write modes', async t => {
  await withPeripheral(async ({ calls, service, characteristic }) => {
    const device = await new Bluetooth().requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const server = await device.gatt.connect()
    const primary = await server.getPrimaryService(service)
    const ch = await primary.getCharacteristic(characteristic)
    t.equal(ch, (await primary.getCharacteristics())[0], 'same characteristic object')
    t.ok(ch.properties.read && ch.properties.notify, 'advertised characteristic properties')
    const input = new Uint8Array([7, 1, 2, 8])
    await ch.writeValueWithResponse(new DataView(input.buffer, 1, 2))
    await ch.writeValueWithoutResponse(input.subarray(0, 1))
    const writes = calls.filter(call => call.command === 'characteristic.writeValue')
    t.same(writes.map(call => call.params.writeWithoutResponse), ['false', 'true'], 'explicit write modes')
    t.same(writes.map(call => [...new Uint8Array(call.body)]), [[1, 2], [7]], 'only bytes in each view are written')
    await t.rejects(ch.writeValueWithResponse(new Uint8Array(513)), e => e.name === 'InvalidModificationError', '512-byte maximum')
    server.disconnect()
    await t.rejects(ch.readValue(), e => e.name === 'InvalidStateError', 'disconnect invalidates the characteristic')
    await device.forget()
  })
})

test('Bluetooth routes matching UUIDs to their individual GATT instances', async t => {
  await withPeripheral(async ({ calls, service, characteristic }) => {
    const device = await new Bluetooth().requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const server = await device.gatt.connect()
    const [first, second] = await server.getPrimaryServices(service)
    t.ok(first !== second && first.uuid === second.uuid, 'two services expose the same UUID')
    t.equal(await server.getPrimaryService(service), first, 'singular service lookup reuses a discovered instance')
    const [a, b] = await first.getCharacteristics(characteristic)
    const c = await second.getCharacteristic(characteristic)
    t.ok(a !== b && a !== c && b !== c && a.uuid === b.uuid && a.uuid === c.uuid, 'three distinct characteristics expose the same UUID')
    t.equal(c.service, second, 'characteristic retains its own service')
    t.equal((await first.getCharacteristics())[1], b, 'unfiltered rediscovery preserves sibling identity')
    t.ok(a.properties.notify && !b.properties.notify, 'siblings have independent properties')
    for (const ch of [a, b, c]) await ch.readValue()
    const reads = calls.filter(call => call.command === 'characteristic.readValue').map(call => call.params)
    t.ok(reads[0].serviceInstanceId === reads[1].serviceInstanceId && reads[0].characteristicInstanceId !== reads[1].characteristicInstanceId, 'siblings use distinct selectors within the same service')
    t.ok(reads[0].serviceInstanceId !== reads[2].serviceInstanceId && reads[0].characteristicInstanceId === reads[2].characteristicInstanceId, 'the parent distinguishes locally identical selectors')
    if (navigator.bluetooth instanceof Bluetooth) {
      const delivered = []
      for (const ch of [a, b, c]) ch.addEventListener('characteristicvaluechanged', () => delivered.push(ch))
      globalThis.dispatchEvent(new CustomEvent('bluetooth.characteristicvaluechanged', {
        detail: { ...reads[2], value: 'Bw==', encoding: 'base64' }
      }))
      t.ok(delivered.length === 1 && delivered[0] === c, 'notification reaches only its original characteristic')
    }
    server.disconnect()
    await server.connect()
    await t.rejects(b.readValue(), e => e.name === 'InvalidStateError', 'reconnect leaves old sibling references invalid')
    await device.forget()
  })
})

test('included-service and descriptor objects preserve their parent and connection', async t => {
  await withPeripheral(async ({ calls, service, characteristic }) => {
    const device = await new Bluetooth().requestDevice({ acceptAllDevices: true, optionalServices: [service] })
    const server = await device.gatt.connect()
    const primary = await server.getPrimaryService(service)
    const included = await primary.getIncludedService(service)
    t.ok(included !== primary && !included.isPrimary && included.device === device, 'secondary service with the same type')
    t.equal((await primary.getIncludedServices())[0], included, 'included service is stable across lookups')
    const ch = await included.getCharacteristic(characteristic)
    const [first, second] = await ch.getDescriptors()
    t.ok(first !== second && first.characteristic === ch && second.characteristic === ch, 'duplicate descriptor identity and parent')
    t.equal(await ch.getDescriptor(0x2901), first, 'singular lookup reuses first descriptor')
    await t.rejects(ch.getDescriptor(0x2904), e => e.name === 'NotFoundError', 'missing descriptor rejects')
    const value = await second.readValue()
    t.equal(value.getUint8(0), 42, 'descriptor read returns bytes')
    const bytes = Uint8Array.of(7, 8, 9)
    await second.writeValue(bytes.subarray(1, 2))
    bytes[1] = 11
    t.equal(second.value.getUint8(0), 8, 'acknowledged descriptor value owns its bytes')
    const write = calls.find(call => call.command === 'descriptor.writeValue')
    t.same([...new Uint8Array(write.body)], [8], 'only the selected byte was sent')
    t.ok(write.params.serviceInstanceId.endsWith('#secondary') && write.params.descriptorInstanceId.endsWith('#2'), 'native write targets the exact hierarchy')
    await t.rejects(first.writeValue(new Uint8Array(513)), e => e.name === 'InvalidModificationError', 'oversized descriptor write rejects')
    server.disconnect()
    await t.rejects(first.readValue(), e => e.name === 'InvalidStateError', 'disconnected descriptor rejects')
    await device.forget()
  })
})
