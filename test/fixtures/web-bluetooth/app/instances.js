function check (condition, message) {
  if (!condition) throw new Error(message)
}

const delay = ms => new Promise(resolve => setTimeout(resolve, ms))

/** Exercise the fixture's two equal-UUID services and three equal-UUID characteristics. */
export async function checkInstances (device, serviceUUID, characteristicUUID) {
  const server = await device.gatt.connect()
  const services = await server.getPrimaryServices(serviceUUID)
  check(services.length === 2 && services[0] !== services[1] && services[0].uuid === services[1].uuid, 'Expected two distinct services with the same UUID')
  const all = await server.getPrimaryServices()
  check(services.every(service => all.includes(service)), 'Service identity changed across discovery')
  check(services.includes(await server.getPrimaryService(serviceUUID)), 'Singular lookup returned a new service')
  const groups = []
  for (const service of services) {
    const chars = await service.getCharacteristics(characteristicUUID)
    const again = await service.getCharacteristics()
    check(chars.every(ch => ch.service === service && again.includes(ch)), 'Characteristic lost its parent or identity')
    check(chars.includes(await service.getCharacteristic(characteristicUUID)), 'Singular lookup returned a new characteristic')
    groups.push(chars)
  }
  const siblings = groups.find(group => group.length === 2)
  const other = groups.find(group => group.length === 1)
  check(siblings && other, 'Expected two siblings and one characteristic on the other service')
  const attributes = [...siblings, ...other]
  check(new Set(attributes).size === 3 && new Set(attributes.map(ch => ch.uuid)).size === 1, 'Characteristics with the same UUID were merged')

  const initial = []
  const received = attributes.map(() => [])
  const listeners = received.map(values => e => values.push(e.target.value.getUint8(0)))
  const subscribed = new Set()
  try {
    for (const [i, ch] of attributes.entries()) {
      const value = await ch.readValue()
      initial.push(new Uint8Array(value.buffer, value.byteOffset, value.byteLength).slice())
      ch.addEventListener('characteristicvaluechanged', listeners[i])
      await ch.startNotifications()
      subscribed.add(ch)
    }
    for (const [i, ch] of attributes.entries()) {
      const bytes = Uint8Array.of(0x60 + i)
      if (i === 1) await ch.writeValueWithoutResponse(bytes)
      else await ch.writeValueWithResponse(bytes)
    }
    for (let i = 0; i < 50 && received.some(values => !values.length); i++) await delay(100)
    for (const [i, values] of received.entries()) {
      check(values.length === 1 && values[0] === 0x60 + i, 'Notification reached the wrong instance')
    }
    await attributes[0].stopNotifications()
    subscribed.delete(attributes[0])
    await attributes[0].writeValueWithResponse(Uint8Array.of(0x70))
    await attributes[1].writeValueWithResponse(Uint8Array.of(0x71))
    for (let i = 0; i < 50 && received[1].length < 2; i++) await delay(100)
    check(received[0].length === 1 && received[1].length === 2 && received[1][1] === 0x71 && received[2].length === 1, 'Unsubscribe affected another instance')
    for (const [i, expected] of [0x70, 0x71, 0x62].entries()) {
      check((await attributes[i].readValue()).getUint8(0) === expected, 'Write changed the wrong instance')
    }
  } finally {
    for (const [i, ch] of attributes.entries()) ch.removeEventListener('characteristicvaluechanged', listeners[i])
    for (const ch of subscribed) await ch.stopNotifications()
    for (const [i, value] of initial.entries()) await attributes[i].writeValueWithResponse(value)
  }
}
