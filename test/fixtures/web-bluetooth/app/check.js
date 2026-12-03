import { checkCoverage, chooseCoverageDevice } from './coverage.js'
import { checkInstances } from './instances.js'

const element = id => document.getElementById(id)
const log = message => { element('log').textContent += message + '\n' }
const devices = new Map()
let characteristic

function display (view) {
  return Array.from(new Uint8Array(view.buffer, view.byteOffset, view.byteLength), b => b.toString(16).padStart(2, '0')).join(' ')
}

function track (device) {
  if (!devices.has(device.id)) {
    devices.set(device.id, device)
    const option = document.createElement('option')
    option.value = device.id
    option.textContent = device.name || device.id
    element('devices').append(option)
    device.addEventListener('gattserverdisconnected', () => {
      if (characteristic?.service.device === device) characteristic = undefined
      log('Disconnected ' + option.textContent)
    })
  }
}

function on (id, action) {
  element(id).onclick = async () => {
    try {
      await action(devices.get(element('devices').value))
    } catch (err) {
      log(err.name + ' — ' + err.message)
    }
  }
}

function payload () {
  const hex = element('hex').value.replace(/\s+/g, '')
  if (!/^(?:[0-9a-f]{2})+$/i.test(hex)) throw new TypeError('Enter whole hex bytes')
  return Uint8Array.from(hex.match(/../g), pair => parseInt(pair, 16))
}

function selected (device) {
  if (!device) throw new Error('Choose or load a device first')
  return device
}

function attribute (device) {
  if (!characteristic || characteristic.service.device !== selected(device)) throw new Error('Connect to the selected device first')
  return characteristic
}

on('choose', async () => {
  const device = await navigator.bluetooth.requestDevice({ acceptAllDevices: true, optionalServices: [element('service').value.trim()] })
  track(device)
  element('devices').value = device.id
  log('Granted ' + device.id)
})
on('list', async () => {
  const granted = await navigator.bluetooth.getDevices()
  for (const device of granted) track(device)
  log('Saved devices: ' + granted.length)
})
on('connect', async device => {
  const server = await selected(device).gatt.connect()
  const service = await server.getPrimaryService(element('service').value.trim())
  characteristic = await service.getCharacteristic(element('attribute').value.trim())
  characteristic.removeEventListener('characteristicvaluechanged', changed)
  characteristic.addEventListener('characteristicvaluechanged', changed)
  log('Connected to ' + characteristic.uuid)
})
function changed (event) { log('Notification ' + display(event.target.value)) }
on('read', async device => log('Read ' + display(await attribute(device).readValue())))
on('start', async device => { await attribute(device).startNotifications(); log('Notifications enabled') })
on('stop', async device => { await attribute(device).stopNotifications(); log('Notifications disabled') })
on('write', async device => { await attribute(device).writeValueWithResponse(payload()); log('Write acknowledged') })
on('command', async device => { await attribute(device).writeValueWithoutResponse(payload()); log('Write submitted') })
on('disconnect', device => selected(device).gatt.disconnect())
on('forget', async device => {
  await selected(device).forget()
  devices.delete(device.id)
  element('devices').selectedOptions[0]?.remove()
  log('Forgot ' + device.id)
})

on('instances', async device => {
  await checkInstances(selected(device), element('service').value.trim(), element('attribute').value.trim())
  log('Duplicate instance check passed')
})

on('coverage', async () => {
  const service = element('service').value.trim()
  const device = await chooseCoverageDevice(service)
  track(device)
  element('devices').value = device.id
  await checkCoverage(device, service, element('attribute').value.trim())
  log('Extended Bluetooth check passed')
})
