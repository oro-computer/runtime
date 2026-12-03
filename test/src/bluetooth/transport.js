/** Run a Bluetooth API check with an in-memory peripheral at the XHR boundary. */
export async function withPeripheral (run) {
  const { prototype } = globalThis.XMLHttpRequest
  const open = prototype.open
  const previous = Object.getOwnPropertyDescriptor(navigator, 'userActivation')
  const activation = { isActive: true }
  const calls = []
  const device = { id: 'granted-peripheral', name: 'Thermometer' }
  const service = '0000180f-0000-1000-8000-00805f9b34fb'
  const characteristic = '00002a19-0000-1000-8000-00805f9b34fb'
  const serviceIds = [service + '#1', service + '#2']
  const characteristicIds = [characteristic + '#3', characteristic + '#4']
  let granted = false
  const radio = { available: true, serviceIds: [...serviceIds], characteristicIds: [...characteristicIds], failRead: false }
  Object.defineProperty(navigator, 'userActivation', { configurable: true, value: activation })
  prototype.open = function (method, uri, ...rest) {
    const url = new URL(uri, globalThis.location.href)
    if (url.protocol !== 'ipc:' || !url.hostname.startsWith('bluetooth.')) {
      return open.call(this, method, uri, ...rest)
    }
    const command = url.hostname.slice('bluetooth.'.length)
    this.send = body => {
      const params = Object.fromEntries(url.searchParams)
      calls.push({ command, params, body, method })
      let data = {}
      let response
      let err
      switch (command) {
        case 'observeAvailability': data = { notifications: !!radio.availabilityEvents }; break
        case 'getAvailability': data = { available: radio.available }; break
        case 'requestDevice': granted = true; data = { device }; break
        case 'getDevices': data = { devices: granted ? [device] : [] }; break
        case 'queryPermission': {
          const { deviceId, filters } = JSON.parse(params.options)
          const matches = (!filters || filters.some(filter => filter.name === device.name)) &&
            (deviceId === undefined || deviceId === device.id)
          data = { devices: granted && matches ? [device] : [] }
          break
        }
        case 'device.forget': granted = false; break
        case 'gatt.getPrimaryService': data = { service, instanceId: serviceIds[0] }; break
        case 'gatt.getPrimaryServices': data = { services: radio.serviceIds.map(() => service), instanceIds: radio.serviceIds }; break
        case 'service.getCharacteristics': {
          const ids = params.serviceInstanceId === serviceIds[0] ? radio.characteristicIds : radio.characteristicIds.slice(0, 1)
          data = {
            characteristics: ids.map(() => characteristic),
            instanceIds: ids,
            propertiesByCharacteristic: Object.fromEntries(ids.map((id, i) => [id, { read: true, notify: i === 0 }]))
          }
          break
        }
        case 'service.getIncludedServices':
          data = [{ uuid: service, id: service + '#secondary', primary: false }]
          break
        case 'characteristic.getDescriptors': {
          const uuid = '00002901-0000-1000-8000-00805f9b34fb'
          data = params.descriptor && params.descriptor !== uuid ? [] : [1, 2].map(n => ({ uuid, id: uuid + '#' + n }))
          break
        }
        case 'descriptor.readValue':
        case 'characteristic.readValue':
          if (radio.failRead) err = { type: 'NetworkError', message: 'Disconnected' }
          else response = Uint8Array.of(42).buffer
          break
      }
      const json = JSON.stringify({ source: url.hostname, data, err })
      Object.defineProperties(this, {
        readyState: { value: this.DONE },
        status: { value: 200 },
        response: { value: response ?? json },
        responseText: { value: response ? '' : json }
      })
      this.getAllResponseHeaders = () => response ? 'content-type: application/octet-stream' : 'content-type: application/json'
      this.dispatchEvent(new Event('readystatechange'))
      this.dispatchEvent(new Event('load'))
    }
  }
  try {
    await run({ activation, calls, service, characteristic, radio })
  } finally {
    prototype.open = open
    if (previous) Object.defineProperty(navigator, 'userActivation', previous)
    else delete navigator.userActivation
  }
}
