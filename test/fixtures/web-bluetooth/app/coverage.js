const secondary = '7cad2a70-b5a9-42d3-aaab-d69f45091103'
const descriptorUUID = '7cad2a70-b5a9-42d3-aaab-d69f45091104'

function check (condition, message) {
  if (!condition) throw new Error(message)
}

/** Select the fixture and grant both the parent and included service. */
export function chooseCoverageDevice (service) {
  return navigator.bluetooth.requestDevice({
    filters: [{ namePrefix: 'Oro' }],
    optionalServices: [service, secondary],
    optionalManufacturerData: [1]
  })
}

/** Exercise included-service discovery, descriptor access and abortable advertisement delivery. */
export async function checkCoverage (device, serviceUUID, characteristicUUID) {
  const grants = await navigator.permissions.query({ name: 'bluetooth', deviceId: device.id })
  check(grants.state === 'granted' && grants.devices.includes(device), 'Missing device permission')
  if (device.name !== null) {
    const matching = await navigator.permissions.query({ name: 'bluetooth', filters: [{ name: device.name }] })
    check(matching.devices.includes(device), 'Selected name does not match the saved grant')
  }
  if (device.name === 'Oro fixture') {
    const result = await navigator.permissions.query({
      name: 'bluetooth',
      filters: [{
        services: [serviceUUID],
        manufacturerData: [{ companyIdentifier: 1, dataPrefix: Uint8Array.of(1, 2) }],
        serviceData: [{ service: serviceUUID, dataPrefix: Uint8Array.of(0x20), mask: Uint8Array.of(0xf0) }]
      }]
    })
    check(result.devices.includes(device), 'Advertised data does not match the saved grant')
    const optional = await navigator.permissions.query({ name: 'bluetooth', filters: [{ services: [secondary] }] })
    check(!optional.devices.includes(device), 'An optional GATT service matched an advertisement filter')
  }
  const controller = new AbortController()
  let timer
  let listener
  try {
    await device.watchAdvertisements({ signal: controller.signal })
    check(device.watchingAdvertisements, 'Watch did not start')
    const event = await new Promise((resolve, reject) => {
      listener = resolve
      device.addEventListener('advertisementreceived', resolve, { once: true })
      timer = setTimeout(() => reject(new Error('No fixture advertisement within 20 seconds')), 20000)
    })
    check(event.device === device && event.type === 'advertisementreceived', 'Unexpected advertising device')
  } finally {
    clearTimeout(timer)
    if (listener) device.removeEventListener('advertisementreceived', listener)
    controller.abort()
  }
  check(!device.watchingAdvertisements, 'Aborting left the watch active')
  const server = await device.gatt.connect()
  const service = await server.getPrimaryService(serviceUUID)
  const included = await service.getIncludedService(secondary)
  check(!included.isPrimary && (await service.getIncludedServices()).includes(included), 'Secondary service identity changed')
  const characteristic = await included.getCharacteristic(characteristicUUID)
  const list = await characteristic.getDescriptors(descriptorUUID)
  check(list.length === 2 && list[0] !== list[1], 'Duplicate descriptors were merged')
  check(list.includes(await characteristic.getDescriptor(descriptorUUID)), 'Singular lookup lost descriptor identity')
  const originals = []
  try {
    for (const descriptor of list) originals.push(await descriptor.readValue())
    for (const [i, descriptor] of list.entries()) await descriptor.writeValue(Uint8Array.of(0, 0x64 + i, 0).subarray(1, 2))
    for (const [i, descriptor] of list.entries()) {
      const bytes = await descriptor.readValue()
      check(bytes.byteLength === 1 && bytes.getUint8(0) === 0x64 + i, 'Descriptor readback mismatch')
    }
  } finally {
    for (const [i, value] of originals.entries()) await list[i].writeValue(value)
  }
  server.disconnect()
  let stale = false
  try { await list[0].readValue() } catch (err) { stale = err.name === 'InvalidStateError' }
  check(stale, 'Old descriptor survived disconnect')
}
