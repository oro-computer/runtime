/* global EventTarget, DOMException, MutationObserver */
// Web Bluetooth for the committed application document.

import { CharacteristicEventTarget, ServiceEventTarget, DeviceEventTarget, ValueEvent, setEventParent, onObservation, getHandler, setHandler } from './bluetooth-events.js'
import { allowsBluetooth, bluetoothDocument, bluetoothDocumentOwner, checkBluetoothPolicy, inheritedBluetoothDocument, inheritedBluetoothRequest, installBluetoothFrameOwner } from './bluetooth-document.js'
import { BluetoothUUID } from './bluetooth-uuid.js'

const inherited = inheritedBluetoothDocument() && !!bluetoothDocumentOwner()
const { default: ipc, maybeMakeError } = inherited
  ? {
      default: {
        request: inheritedBluetoothRequest,
        write: (command, params, bytes) => inheritedBluetoothRequest(command, params, null, bytes)
      },
      maybeMakeError: error => new DOMException(error.message, error.name ?? error.type)
    }
  : await import('../ipc.js')
const { BluetoothPermissionResult } = inherited ? globalThis.top : await import('./permissions.js')

/**
 * @typedef {string|number} BluetoothUUIDValue
 * @typedef {{ dataPrefix?: BufferSource|number[], mask?: BufferSource|number[], dataMask?: BufferSource|number[] }} BluetoothDataFilter
 * @typedef {{ services?: BluetoothUUIDValue[], name?: string, namePrefix?: string, manufacturerData?: (BluetoothDataFilter & { companyIdentifier: number })[], serviceData?: (BluetoothDataFilter & { service: BluetoothUUIDValue })[] }} BluetoothDeviceFilter
 * @typedef {{ acceptAllDevices?: boolean, filters?: BluetoothDeviceFilter[], exclusionFilters?: BluetoothDeviceFilter[], optionalServices?: BluetoothUUIDValue[], optionalManufacturerData?: number[], servicesMatch?: 'all'|'any', timeoutMs?: number }} BluetoothRequestOptions
 */

const devices = new Map()
const characteristics = new Map()
const characteristicValues = new WeakMap()
const instanceIds = new WeakMap()
const descriptors = new WeakMap()
const watches = new WeakMap()
const discovery = new WeakMap()
const invalidAttributes = new WeakSet()
const serviceObservers = new WeakMap()
let observedTargets = 0
let stopServiceObserver

function stopObservingTarget () {
  if (--observedTargets === 0) {
    stopServiceObserver?.()
    stopServiceObserver = null
  }
}

const abandonedObservers = new FinalizationRegistry(stopObservingTarget)

const refreshes = new WeakMap()

async function refreshDevice (device, active, observedOnly) {
  const server = device.gatt
  const queries = discovery.get(server)
  if (!queries || !server.connected) return
  const pending = refreshes.get(server)
  if (pending) {
    if (!observedOnly) pending.changed = true
    return
  }
  const state = { changed: false }
  refreshes.set(server, state)
  try {
    const all = !observedOnly || serviceObservers.has(device) || serviceObservers.has(deviceOwners.get(device))
    const observedService = [...server._services.values()].some(service => serviceObservers.has(service))
    for (const [owner, collections] of queries) {
      if (!all && !serviceObservers.has(owner.service ?? owner) && !(owner === server && observedService)) continue
      for (const collection of collections.values()) {
        for (const read of collection.reads.values()) {
          if (!active() || discovery.get(server) !== queries) return
          if (!queries.has(owner)) break
          try { await read() } catch { /* Keep the last successful discovery. */ }
        }
      }
    }
  } finally {
    refreshes.delete(server)
    if (state.changed && discovery.get(server) === queries) {
      queueMicrotask(() => refreshDevice(device, () => true, false))
    }
  }
}

async function refreshObservedServices (active) {
  for (const device of devices.values()) {
    if (!active()) return
    await refreshDevice(device, active, true)
  }
}

function observeServiceEvents (target) {
  for (const type of ['serviceadded', 'servicechanged', 'serviceremoved']) {
    onObservation(target, type, () => {
      if (!serviceObservers.has(target)) {
        ++observedTargets
        abandonedObservers.register(target, null, target)
      }
      serviceObservers.set(target, (serviceObservers.get(target) ?? 0) + 1)
      stopServiceObserver ??= observeChanges(refreshObservedServices)
      return () => {
        const count = serviceObservers.get(target) - 1
        if (count) {
          serviceObservers.set(target, count)
        } else {
          serviceObservers.delete(target)
          abandonedObservers.unregister(target)
          stopObservingTarget()
        }
      }
    })
  }
}

const deviceOwners = new WeakMap()

function invalidateAttribute (attribute, server) {
  invalidAttributes.add(attribute)
  discovery.get(server)?.delete(attribute)
  if (attribute instanceof BluetoothRemoteGATTService) {
    server._services.delete(instanceIds.get(attribute))
    for (const ch of characteristics.values()) {
      if (ch.service === attribute) invalidateAttribute(ch, server)
    }
  } else if (attribute instanceof BluetoothRemoteGATTCharacteristic) {
    characteristics.delete(keyFor(attribute.service.device.id, instanceIds.get(attribute.service), instanceIds.get(attribute)))
    setEventParent(attribute, null)
  } else {
    descriptors.get(attribute.characteristic)?.delete(instanceIds.get(attribute))
  }
}

// Compare only the portion covered by a successful discovery. A filtered result
// cannot remove an unrelated service or a sibling with a different UUID.
function recordDiscovery (server, owner, method, uuid, result) {
  if (!discovery.has(server)) discovery.set(server, new Map())
  const queries = discovery.get(server)
  if (!queries.has(owner)) queries.set(owner, new Map())
  const collections = queries.get(owner)
  if (!collections.has(method)) collections.set(method, { known: new Map(), reads: new Map() })
  const { known, reads } = collections.get(method)
  const current = new Set(result)
  const primary = method === 'getPrimaryServices'
  const included = method === 'getIncludedServices'
  let changed = false
  const events = []
  for (const attribute of known.keys()) {
    if ((uuid && attribute.uuid !== uuid) || current.has(attribute)) continue
    known.delete(attribute)
    if (!included) invalidateAttribute(attribute, server)
    if (primary) events.push([attribute, 'serviceremoved'])
    else changed = true
  }
  for (const attribute of result) {
    const flags = attribute.properties ? JSON.stringify(attribute.properties) : ''
    if (known.has(attribute)) {
      if (known.get(attribute) !== flags) changed = true
    } else if (reads.has('') || reads.has(attribute.uuid)) {
      if (primary) events.push([attribute, 'serviceadded'])
      else changed = true
    }
    known.set(attribute, flags)
  }
  if (!reads.has('')) {
    if (!uuid) reads.clear()
    reads.set(uuid ?? '', () => owner[method](uuid || undefined))
  }
  if (changed) events.push([owner.service ?? owner, 'servicechanged'])
  for (const [target, type] of events) {
    target.dispatchEvent(new Event(type, { bubbles: true }))
    if (type === 'serviceremoved') setEventParent(target, null)
  }
  return result
}

function requireAttributes (items) {
  if (!items.length) throw new DOMException('No matching Bluetooth attribute', 'NotFoundError')
  return items
}
const keyFor = (id, service, characteristic) => [id, service, characteristic].join('|')
let lastActivation = -Infinity

async function requestBluetooth (route, params = {}, options) {
  checkBluetoothPolicy()
  return ipc.request(route, { ...params, document: await bluetoothDocument() }, options)
}

function checkActivation () {
  if (!(navigator.userActivation?.isActive ?? (performance.now() - lastActivation < 5000))) {
    throw new DOMException('Selecting a Bluetooth device requires user activation', 'SecurityError')
  }
}

function deviceFor (detail, bluetooth) {
  let device = devices.get(detail.id)
  if (!device) {
    device = new BluetoothDevice(detail)
    setEventParent(device, bluetooth)
    deviceOwners.set(device, bluetooth)
    devices.set(detail.id, device)
  } else {
    updateDeviceMetadataFromDetail(device, detail)
  }
  return device
}

const clampByte = (value, label) => {
  const n = Number(value)
  if (!Number.isFinite(n) || !Number.isInteger(n) || n < 0 || n > 255) {
    throw new TypeError(`${label} entries must be integers between 0 and 255`)
  }
  return n
}

const toByteArray = (value, label) => {
  if (value == null) return undefined
  if (Array.isArray(value)) {
    return value.map((entry) => clampByte(entry, label))
  }
  if (ArrayBuffer.isView(value)) {
    return Array.from(
      new Uint8Array(value.buffer, value.byteOffset, value.byteLength)
    )
  }
  if (
    value instanceof ArrayBuffer ||
    (typeof SharedArrayBuffer === 'function' &&
      value instanceof SharedArrayBuffer)
  ) {
    return Array.from(new Uint8Array(value))
  }
  throw new TypeError(
    `${label} must be an ArrayBuffer, TypedArray, or array of numbers`
  )
}

function dataPattern (entry, field) {
  if (!entry || typeof entry !== 'object') throw new TypeError(field + ' entries must be objects')
  const dataPrefix = toByteArray(entry.dataPrefix, field + '.dataPrefix')
  const mask = toByteArray(entry.mask ?? entry.dataMask, field + '.mask')
  if (dataPrefix && !dataPrefix.length) throw new TypeError(field + '.dataPrefix must be non-empty')
  if (mask && (!dataPrefix || mask.length !== dataPrefix.length)) {
    throw new TypeError(field + '.mask length must match dataPrefix length')
  }
  return { dataPrefix, mask }
}

const normalizeDeviceFilter = (filter) => {
  if (!filter || typeof filter !== 'object') {
    throw new TypeError('BluetoothDeviceFilter must be an object')
  }
  const normalized = {}
  if (filter.services !== undefined) {
    if (!Array.isArray(filter.services) || !filter.services.length) throw new TypeError('services must be a non-empty array')
    normalized.services = filter.services.map(BluetoothUUID.getService)
  }
  for (const field of ['name', 'namePrefix']) {
    if (filter[field] === undefined) continue
    const value = filter[field]
    if (typeof value !== 'string' || new TextEncoder().encode(value).length > 248) throw new TypeError('Invalid Bluetooth device name')
    if (field === 'namePrefix' && !value.length) throw new TypeError('namePrefix must be non-empty')
    normalized[field] = value
  }
  if (filter.manufacturerData !== undefined) {
    if (!Array.isArray(filter.manufacturerData) || !filter.manufacturerData.length) throw new TypeError('manufacturerData must be a non-empty array')
    normalized.manufacturerData = filter.manufacturerData.map(entry => {
      const { dataPrefix, mask } = dataPattern(entry, 'manufacturerData')
      const companyIdentifier = Number(entry.companyIdentifier)
      if (!Number.isInteger(companyIdentifier) || companyIdentifier < 0 || companyIdentifier > 65535) throw new TypeError('Invalid company identifier')
      return { companyIdentifier, dataPrefix, dataMask: mask }
    })
  }
  if (filter.serviceData !== undefined) {
    if (!Array.isArray(filter.serviceData) || !filter.serviceData.length) throw new TypeError('serviceData must be a non-empty array')
    normalized.serviceData = filter.serviceData.map(entry => ({ ...dataPattern(entry, 'serviceData'), service: BluetoothUUID.getService(entry.service) }))
  }
  if (!Object.keys(normalized).length) throw new TypeError('Device filter must include at least one condition')
  return normalized
}

const normalizeRequestDeviceOptionsForIPC = (options) => {
  const normalized = {}
  normalized.acceptAllDevices = !!options.acceptAllDevices
  if (Array.isArray(options.filters)) {
    normalized.filters = options.filters.map(normalizeDeviceFilter)
  }
  if (Array.isArray(options.optionalServices)) {
    normalized.optionalServices = options.optionalServices.map(BluetoothUUID.getService)
  }
  if (options.optionalManufacturerData !== undefined) {
    if (!Array.isArray(options.optionalManufacturerData) || options.optionalManufacturerData.some(id => !Number.isInteger(id) || id < 0 || id > 65535)) {
      throw new TypeError('optionalManufacturerData must contain 16-bit company identifiers')
    }
    normalized.optionalManufacturerData = options.optionalManufacturerData
  }
  if (options.exclusionFilters !== undefined) {
    if (options.acceptAllDevices || !Array.isArray(options.exclusionFilters) || !options.exclusionFilters.length) {
      throw new TypeError('exclusionFilters require filters and must be non-empty')
    }
    normalized.exclusionFilters = options.exclusionFilters.map(normalizeDeviceFilter)
  }
  if (options.servicesMatch != null) {
    const mode = String(options.servicesMatch).toLowerCase()
    if (mode !== 'all' && mode !== 'any') {
      throw new TypeError("servicesMatch must be 'all' or 'any'")
    }
    normalized.servicesMatch = mode
  }
  if (options.timeoutMs != null) {
    const timeout = Number(options.timeoutMs)
    if (!Number.isFinite(timeout) || timeout <= 0) {
      throw new TypeError('timeoutMs must be a positive number')
    }
    normalized.timeoutMs = Math.trunc(timeout)
  }
  return normalized
}

const decodeBase64ToArrayBuffer = (value) => {
  if (typeof value !== 'string') return null
  try {
    if (typeof atob === 'function') {
      const binary = atob(value)
      const buffer = new ArrayBuffer(binary.length)
      const view = new Uint8Array(buffer)
      for (let i = 0; i < binary.length; ++i) view[i] = binary.charCodeAt(i)
      return buffer
    }
    if (typeof Buffer === 'function' && typeof Buffer.from === 'function') {
      const buf = Buffer.from(value, 'base64')
      const arrayBuffer = new ArrayBuffer(buf.length)
      const view = new Uint8Array(arrayBuffer)
      for (let i = 0; i < buf.length; ++i) view[i] = buf[i]
      return arrayBuffer
    }
    return null
  } catch {
    return null
  }
}

/** @template K */
class BluetoothDataMap {
  /** @type {Map<K, DataView>} */
  #data

  /** @param {Iterable<[K, DataView]>} [entries] */
  constructor (entries) { this.#data = new Map(entries) }

  get size () { return this.#data.size }
  /** @param {K} key */
  get (key) { return this.#data.get(key) }
  /** @param {K} key */
  has (key) { return this.#data.has(key) }
  entries () { return this.#data.entries() }
  keys () { return this.#data.keys() }
  values () { return this.#data.values() }
  [Symbol.iterator] () { return this.entries() }

  /**
   * @param {(value: DataView, key: K, map: BluetoothDataMap<K>) => void} callback
   * @param {unknown} [thisArg]
   */
  forEach (callback, thisArg) {
    this.#data.forEach((value, key) => callback.call(thisArg, value, key, this))
  }
}

/**
 * Manufacturer identifiers and their advertised byte values.
 * @extends {BluetoothDataMap<number>}
 */
class BluetoothManufacturerDataMap extends BluetoothDataMap {
  get (key) { return super.get(Number(key)) }
  has (key) { return super.has(Number(key)) }
}

/**
 * Service UUIDs and their advertised byte values.
 * @extends {BluetoothDataMap<string>}
 */
class BluetoothServiceDataMap extends BluetoothDataMap {}

const createManufacturerMap = (entries) => {
  const values = []
  if (!Array.isArray(entries)) return new BluetoothManufacturerDataMap()
  for (const entry of entries) {
    const companyId = Number(entry?.companyId ?? entry?.companyIdentifier)
    if (!Number.isInteger(companyId)) continue
    const encoding =
      typeof entry?.encoding === 'string'
        ? entry.encoding.toLowerCase()
        : 'base64'
    if (encoding !== 'base64') continue
    const buffer = decodeBase64ToArrayBuffer(entry?.data ?? '')
    if (!buffer) continue
    values.push([companyId, new DataView(buffer)])
  }
  return new BluetoothManufacturerDataMap(values)
}

const updateDeviceMetadataFromDetail = (device, detail) => {
  if (!device || !detail) return
  if (typeof detail.name === 'string') {
    try {
      device.name = detail.name
    } catch {}
  }
  if (Array.isArray(detail.services)) {
    device.uuids = detail.services.map((s) => String(s).toLowerCase())
  }
  if (Array.isArray(detail.manufacturerData)) {
    const map = createManufacturerMap(detail.manufacturerData)
    if (map.size > 0) device.manufacturerData = map
  } else if (
    detail.manufacturerDataMap instanceof Map &&
    detail.manufacturerDataMap.size > 0
  ) {
    device.manufacturerData = detail.manufacturerDataMap
  }
}

function invalidateDevice (device) {
  const server = device.gatt
  server.connected = false
  server._generation++
  discovery.delete(server)
  for (const service of server._services.values()) setEventParent(service, null)
  server._services.clear()
  for (const [key, ch] of characteristics) {
    if (ch.service.device === device) characteristics.delete(key)
  }
}

function assertCurrent (attribute) {
  const characteristic = attribute.characteristic ?? attribute
  const service = characteristic.service ?? characteristic
  if (invalidAttributes.has(attribute) || invalidAttributes.has(characteristic) || invalidAttributes.has(service) ||
      service._generation !== service.device.gatt._generation) {
    throw new DOMException('Bluetooth attribute is no longer available', 'InvalidStateError')
  }
}

function serviceFor (server, uuid, id = uuid, primary = true) {
  if (!server._services.has(id)) {
    const service = new BluetoothRemoteGATTService(server, uuid, primary)
    setEventParent(service, server.device)
    instanceIds.set(service, id)
    server._services.set(id, service)
  }
  return server._services.get(id)
}

function characteristicParams (ch) {
  return {
    deviceId: ch.service.device.id,
    service: ch.service.uuid,
    serviceInstanceId: instanceIds.get(ch.service),
    characteristic: ch.uuid,
    characteristicInstanceId: instanceIds.get(ch)
  }
}

function bufferView (value) {
  if (!ArrayBuffer.isView(value) && !(value instanceof ArrayBuffer)) {
    throw new TypeError('value must be a BufferSource')
  }
  return ArrayBuffer.isView(value)
    ? new Uint8Array(value.buffer, value.byteOffset, value.byteLength)
    : new Uint8Array(value)
}

function valueBytes (value) {
  const view = bufferView(value)
  if (view.byteLength > 512) {
    throw new DOMException('Bluetooth values are limited to 512 bytes', 'InvalidModificationError')
  }
  return view.slice()
}

async function writeCharacteristic (ch, value, withoutResponse) {
  checkBluetoothPolicy()
  assertCurrent(ch)
  const res = await ipc.write('bluetooth.characteristic.writeValue', {
    ...characteristicParams(ch),
    writeWithoutResponse: withoutResponse,
    document: await bluetoothDocument()
  }, valueBytes(value))
  if (res?.err) throw maybeMakeError(res.err, writeCharacteristic)
}

async function attributeList (route, params, service) {
  assertCurrent(service)
  const res = await requestBluetooth(route, params)
  assertCurrent(service)
  if (res?.err?.name === 'NotFoundError') return []
  if (res?.err) throw maybeMakeError(res.err, attributeList)
  return res.data ?? []
}

/** A GATT descriptor belonging to a single characteristic instance. */
class BluetoothRemoteGATTDescriptor {
  /** @type {DataView|null} */
  #value = null
  #characteristic
  #uuid

  /**
   * @param {BluetoothRemoteGATTCharacteristic} characteristic
   * @param {string} uuid
   */
  constructor (characteristic, uuid) {
    this.#characteristic = characteristic
    this.#uuid = uuid
  }

  get characteristic () { return this.#characteristic }
  get uuid () { return this.#uuid }
  get value () { return this.#value }

  #params () {
    return { ...characteristicParams(this.characteristic), descriptor: this.uuid, descriptorInstanceId: instanceIds.get(this) }
  }

  /**
   * Read the current descriptor value.
   * @returns {Promise<DataView>}
   */
  async readValue () {
    assertCurrent(this)
    const res = await requestBluetooth('bluetooth.descriptor.readValue', this.#params(), { responseType: 'arraybuffer' })
    if (res?.err) throw maybeMakeError(res.err, this.readValue)
    assertCurrent(this)
    const bytes = res.data
    this.#value = ArrayBuffer.isView(bytes) ? new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength) : new DataView(bytes ?? new ArrayBuffer(0))
    return this.value
  }

  /**
   * Write a descriptor and retain its acknowledged value.
   * @param {BufferSource} value
   * @returns {Promise<void>}
   */
  async writeValue (value) {
    assertCurrent(this)
    checkBluetoothPolicy()
    const bytes = valueBytes(value)
    const res = await ipc.write('bluetooth.descriptor.writeValue', { ...this.#params(), document: await bluetoothDocument() }, bytes)
    if (res?.err) throw maybeMakeError(res.err, this.writeValue)
    assertCurrent(this)
    this.#value = new DataView(bytes.buffer)
  }
}

/**
 * A remote characteristic. Notifications update its value and dispatch characteristicvaluechanged.
 */
class BluetoothRemoteGATTCharacteristic extends CharacteristicEventTarget {
  constructor (service, uuid) {
    super()
    this.service = service
    this.uuid = String(uuid).toLowerCase()
    this.properties = Object.freeze({
      broadcast: false,
      read: false,
      writeWithoutResponse: false,
      write: false,
      notify: false,
      indicate: false,
      authenticatedSignedWrites: false,
      reliableWrite: false,
      writableAuxiliaries: false
    })
  }

  /** Most recently read or notified value. @returns {DataView|null} */
  get value () { return characteristicValues.get(this) ?? null }

  /**
   * Discover matching descriptors on this characteristic.
   * @param {BluetoothUUIDValue} [uuid]
   * @returns {Promise<BluetoothRemoteGATTDescriptor[]>}
   */
  async getDescriptors (uuid) {
    const descriptor = uuid === undefined ? '' : BluetoothUUID.getDescriptor(uuid)
    const items = await attributeList('bluetooth.characteristic.getDescriptors', { ...characteristicParams(this), descriptor }, this)
    if (!descriptors.has(this)) descriptors.set(this, new Map())
    const cache = descriptors.get(this)
    const list = items.map(({ id, uuid }) => {
      if (!cache.has(id)) {
        const descriptor = new BluetoothRemoteGATTDescriptor(this, uuid)
        instanceIds.set(descriptor, id)
        cache.set(id, descriptor)
      }
      return cache.get(id)
    })
    return requireAttributes(recordDiscovery(this.service.device.gatt, this, 'getDescriptors', descriptor, list))
  }

  /**
   * Discover the first descriptor of the given type.
   * @param {BluetoothUUIDValue} uuid
   * @returns {Promise<BluetoothRemoteGATTDescriptor>}
   */
  async getDescriptor (uuid) {
    return (await this.getDescriptors(BluetoothUUID.getDescriptor(uuid)))[0]
  }

  /**
   * Read the current characteristic value.
   * @returns {Promise<DataView>}
   */
  async readValue () {
    assertCurrent(this)
    const res = await requestBluetooth(
      'bluetooth.characteristic.readValue',
      characteristicParams(this),
      { responseType: 'arraybuffer' }
    )
    if (res?.err) {
      throw maybeMakeError(
        res.err,
        BluetoothRemoteGATTCharacteristic.prototype.readValue
      )
    }
    assertCurrent(this)
    const data = res?.data
    const dv = ArrayBuffer.isView(data)
      ? new DataView(data.buffer, data.byteOffset, data.byteLength)
      : new DataView(data || new ArrayBuffer(0))
    characteristicValues.set(this, dv)
    this.dispatchEvent(new Event('characteristicvaluechanged', { bubbles: true }))
    return dv
  }

  /**
   * Write a characteristic value.
   * @param {BufferSource} value
   * @returns {Promise<void>}
   */
  async writeValue (value) {
    return this.writeValueWithResponse(value)
  }

  /**
   * @param {BufferSource} value
   * @returns {Promise<void>}
   */
  async writeValueWithResponse (value) {
    return writeCharacteristic(this, value, false)
  }

  /**
   * @param {BufferSource} value
   * @returns {Promise<void>}
   */
  async writeValueWithoutResponse (value) {
    return writeCharacteristic(this, value, true)
  }

  /**
   * Subscribe to characteristic updates.
   * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
   */
  async startNotifications () {
    assertCurrent(this)
    const res = await requestBluetooth(
      'bluetooth.characteristic.startNotifications',
      characteristicParams(this)
    )
    if (res?.err) {
      throw maybeMakeError(
        res.err,
        BluetoothRemoteGATTCharacteristic.prototype.startNotifications
      )
    }
    return this
  }

  /**
   * Unsubscribe from characteristic updates.
   * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
   */
  async stopNotifications () {
    assertCurrent(this)
    const res = await requestBluetooth(
      'bluetooth.characteristic.stopNotifications',
      characteristicParams(this)
    )
    if (res?.err) {
      throw maybeMakeError(
        res.err,
        BluetoothRemoteGATTCharacteristic.prototype.stopNotifications
      )
    }
    return this
  }
}

/**
 * A primary GATT service on a connected device.
 */
class BluetoothRemoteGATTService extends ServiceEventTarget {
  constructor (server, uuid, primary = true) {
    super()
    this.device = server.device
    this.uuid = String(uuid).toLowerCase()
    this.isPrimary = !!primary
    this._generation = server._generation
    observeServiceEvents(this)
  }

  /**
   * Discover the services directly included by this service.
   * @param {BluetoothUUIDValue} [uuid]
   * @returns {Promise<BluetoothRemoteGATTService[]>}
   */
  async getIncludedServices (uuid) {
    const includedService = uuid === undefined ? '' : BluetoothUUID.getService(uuid)
    const items = await attributeList('bluetooth.service.getIncludedServices', {
      deviceId: this.device.id, service: this.uuid, serviceInstanceId: instanceIds.get(this), includedService
    }, this)
    const list = items.map(item => serviceFor(this.device.gatt, item.uuid, item.id, item.primary))
    return requireAttributes(recordDiscovery(this.device.gatt, this, 'getIncludedServices', includedService, list))
  }

  /**
   * Discover the first directly included service of the given type.
   * @param {BluetoothUUIDValue} uuid
   * @returns {Promise<BluetoothRemoteGATTService>}
   */
  async getIncludedService (uuid) {
    return (await this.getIncludedServices(BluetoothUUID.getService(uuid)))[0]
  }

  /**
   * Look up a characteristic.
   * @param {BluetoothUUIDValue} uuid
   * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
   */
  async getCharacteristic (uuid) {
    uuid = BluetoothUUID.getCharacteristic(uuid)
    const [characteristic] = await this.getCharacteristics(uuid)
    if (!characteristic) throw new DOMException('Characteristic not found', 'NotFoundError')
    return characteristic
  }

  /**
   * List matching characteristics.
   * @param {BluetoothUUIDValue} [uuid]
   * @returns {Promise<BluetoothRemoteGATTCharacteristic[]>}
   */
  async getCharacteristics (uuid) {
    assertCurrent(this)
    if (uuid !== undefined) uuid = BluetoothUUID.getCharacteristic(uuid)
    const res = await requestBluetooth('bluetooth.service.getCharacteristics', {
      deviceId: this.device?.id,
      service: this.uuid,
      serviceInstanceId: instanceIds.get(this),
      characteristic: uuid ?? ''
    })
    if (res?.err) {
      if (res.err.name === 'NotFoundError' && !invalidAttributes.has(this) && this._generation === this.device.gatt._generation) {
        recordDiscovery(this.device.gatt, this, 'getCharacteristics', uuid, [])
      }
      throw maybeMakeError(
        res.err,
        BluetoothRemoteGATTService.prototype.getCharacteristics
      )
    }
    const list = Array.isArray(res?.data?.characteristics)
      ? res.data.characteristics
      : []
    const pb = res?.data?.propertiesByCharacteristic || {}
    assertCurrent(this)
    const found = list.map((uuid, index) => {
      const id = res.data.instanceIds?.[index] ?? uuid
      const key = keyFor(this.device.id, instanceIds.get(this), id)
      let ch = characteristics.get(key)
      if (!ch) {
        ch = new BluetoothRemoteGATTCharacteristic(this, uuid)
        setEventParent(ch, this)
        instanceIds.set(ch, id)
        characteristics.set(key, ch)
      }
      if (pb && pb[id]) {
        try {
          ch.properties = Object.freeze({
            broadcast: !!pb[id].broadcast,
            read: !!pb[id].read,
            writeWithoutResponse: !!pb[id].writeWithoutResponse,
            write: !!pb[id].write,
            notify: !!pb[id].notify,
            indicate: !!pb[id].indicate,
            authenticatedSignedWrites: !!pb[id].authenticatedSignedWrites,
            reliableWrite: !!pb[id].reliableWrite,
            writableAuxiliaries: !!pb[id].writableAuxiliaries
          })
        } catch {}
      }
      return ch
    })
    return requireAttributes(recordDiscovery(this.device.gatt, this, 'getCharacteristics', uuid, found))
  }
}

/**
 * The GATT connection for a granted device.
 */
class BluetoothRemoteGATTServer extends EventTarget {
  constructor (device) {
    super()
    this.device = device
    this.connected = false
    this._generation = 0
    this._services = new Map()
  }

  /**
   * Connect to the remote GATT server.
   * @returns {Promise<BluetoothRemoteGATTServer>}
   */
  async connect () {
    const generation = this._generation
    const res = await requestBluetooth('bluetooth.gatt.connect', {
      deviceId: this.device?.id
    })
    if (res?.err) {
      throw maybeMakeError(res.err, BluetoothRemoteGATTServer.prototype.connect)
    }
    if (this._generation !== generation) throw new DOMException('Bluetooth device disconnected', 'NetworkError')
    this.connected = true
    return this
  }

  /**
   * Release this document’s connection.
   * @returns {void}
   */
  disconnect () {
    requestBluetooth('bluetooth.gatt.disconnect', { deviceId: this.device?.id })
      .catch(() => {})
    invalidateDevice(this.device)
  }

  /**
   * Look up a granted primary service.
   * @param {BluetoothUUIDValue} uuid
   * @returns {Promise<BluetoothRemoteGATTService>}
   */
  async getPrimaryService (uuid) {
    return (await this.getPrimaryServices(BluetoothUUID.getService(uuid)))[0]
  }

  /**
   * List granted primary services.
   * @param {BluetoothUUIDValue} [uuid]
   * @returns {Promise<BluetoothRemoteGATTService[]>}
   */
  async getPrimaryServices (uuid) {
    const generation = this._generation
    if (uuid !== undefined) uuid = BluetoothUUID.getService(uuid)
    const res = await requestBluetooth('bluetooth.gatt.getPrimaryServices', {
      deviceId: this.device?.id,
      service: uuid ?? ''
    })
    if (res?.err) {
      if (res.err.name === 'NotFoundError' && this._generation === generation) {
        recordDiscovery(this, this, 'getPrimaryServices', uuid, [])
      }
      throw maybeMakeError(
        res.err,
        BluetoothRemoteGATTServer.prototype.getPrimaryServices
      )
    }
    if (this._generation !== generation) throw new DOMException('Bluetooth device disconnected', 'NetworkError')
    const services = Array.isArray(res?.data?.services)
      ? res.data.services
      : []
    const found = services.map((uuid, index) => serviceFor(this, uuid, res.data.instanceIds?.[index]))
    return requireAttributes(recordDiscovery(this, this, 'getPrimaryServices', uuid, found))
  }
}

/**
 * @typedef {{ signal?: AbortSignal }} WatchAdvertisementsOptions
 * @typedef {{ device: BluetoothDevice, uuids?: BluetoothUUIDValue[], name?: string, appearance?: number, txPower?: number, rssi?: number, manufacturerData?: Iterable<[number, BufferSource]>, serviceData?: Iterable<[BluetoothUUIDValue, BufferSource]> } & EventInit} BluetoothAdvertisingEventInit
 */

/** An advertisement received from a granted device. */
class BluetoothAdvertisingEvent extends Event {
  /**
   * @param {string} type
   * @param {BluetoothAdvertisingEventInit} init
   */
  constructor (type, init) {
    super(type, init)
    if (!(init?.device instanceof BluetoothDevice)) throw new TypeError('A BluetoothDevice is required')
    const copyEntries = (entries, normalize) => Array.from(entries ?? [], ([key, value]) => [
      normalize(key), new DataView(bufferView(value).slice().buffer)
    ])
    this.#init = {
      device: init.device,
      uuids: Object.freeze(Array.from(init.uuids ?? [], BluetoothUUID.getService)),
      name: init.name ?? null,
      appearance: init.appearance ?? null,
      txPower: init.txPower ?? null,
      rssi: init.rssi ?? null,
      manufacturerData: new BluetoothManufacturerDataMap(copyEntries(init.manufacturerData, company => Number(company) & 0xffff)),
      serviceData: new BluetoothServiceDataMap(copyEntries(init.serviceData, BluetoothUUID.getService))
    }
  }

  #init
  get device () { return this.#init.device }
  get uuids () { return this.#init.uuids }
  /** @returns {string|null} */
  get name () { return this.#init.name }
  /** @returns {number|null} */
  get appearance () { return this.#init.appearance }
  /** @returns {number|null} */
  get txPower () { return this.#init.txPower }
  /** @returns {number|null} */
  get rssi () { return this.#init.rssi }
  get manufacturerData () { return this.#init.manufacturerData }
  get serviceData () { return this.#init.serviceData }
}

function endWatch (device, notify = true) {
  const state = watches.get(device)
  if (!state) return
  watches.delete(device)
  for (const signal of state.signals) signal.removeEventListener('abort', state.abort)
  state.reject?.(new DOMException('Advertisement watch aborted', 'AbortError'))
  if (notify) requestBluetooth('bluetooth.device.unwatchAdvertisements', { deviceId: device.id }).catch(() => {})
}

/**
 * A device granted to this application. A lost connection dispatches gattserverdisconnected.
 */
class BluetoothDevice extends DeviceEventTarget {
  /**
   * @param {object} [options]
   * @param {string} [options.id]
   * @param {string} [options.name]
   * @param {string[]} [options.services]
   * @param {any} [options.manufacturerData]
   */
  constructor ({ id = '', name = '', services = [], manufacturerData } = {}) {
    super()
    this.id = String(id)
    this.name = name || null
    observeServiceEvents(this)
    this.gatt = new BluetoothRemoteGATTServer(this)
    this.gattServer = this.gatt // Web Bluetooth compatibility alias
    this.uuids = Array.isArray(services)
      ? services.map((s) => String(s).toLowerCase())
      : []
    this.manufacturerData = createManufacturerMap(manufacturerData)
  }

  /** Whether the runtime is watching this device's advertisements. @returns {boolean} */
  get watchingAdvertisements () { return watches.get(this)?.active === true }

  /**
   * Receive advertisements from this device until aborted or forgotten.
   * @param {WatchAdvertisementsOptions} [options]
   * @returns {Promise<void>}
   */
  async watchAdvertisements ({ signal } = {}) {
    if (signal !== undefined && !(signal instanceof AbortSignal)) throw new TypeError('Expected an AbortSignal')
    if (signal?.aborted) {
      endWatch(this)
      throw new DOMException('Advertisement watch aborted', 'AbortError')
    }
    let state = watches.get(this)
    const starting = !state
    if (starting) {
      state = { signals: new Set(), active: false, abort: () => endWatch(this) }
      watches.set(this, state)
    }
    if (signal && !state.signals.has(signal)) {
      state.signals.add(signal)
      signal.addEventListener('abort', state.abort, { once: true })
    }
    if (state.active) return
    if (!starting) throw new DOMException('Advertisement watch is starting', 'InvalidStateError')
    try {
      const result = await Promise.race([
        requestBluetooth('bluetooth.device.watchAdvertisements', { deviceId: this.id }),
        new Promise((resolve, reject) => { state.reject = reject })
      ])
      if (result.err) throw maybeMakeError(result.err, this.watchAdvertisements)
      if (watches.get(this) !== state) throw new DOMException('Advertisement watch aborted', 'AbortError')
      state.reject = null
      state.active = true
    } catch (err) {
      if (watches.get(this) === state) endWatch(this, false)
      throw err
    }
  }

  /**
   * Revoke this device grant.
   * @returns {Promise<void>}
   */
  async forget () {
    const res = await requestBluetooth('bluetooth.device.forget', {
      deviceId: this.id
    })
    if (res?.err) throw maybeMakeError(res.err, BluetoothDevice.prototype.forget)
    invalidateDevice(this)
    endWatch(this, false)
    devices.delete(this.id)
    setEventParent(this, null)
    grantsChanged()
  }
}

function observeChanges (read) {
  let active = true
  let timer
  const sample = async () => {
    try {
      await read(() => active)
    } catch {
      // Retry a failed sample after the normal interval.
    } finally {
      if (active) timer = setTimeout(sample, 1000)
    }
  }
  sample()
  return () => {
    active = false
    clearTimeout(timer)
  }
}

let grantChannel

const availabilityListeners = new Set()
let availabilitySequence = 0
let stopAvailability

function startAvailability () {
  const observer = String(++availabilitySequence)
  let token
  let closed = false
  let previous
  let signals = 0
  const update = (available, transition) => {
    const changed = previous !== available && (previous !== undefined || transition)
    previous = available
    if (changed) for (const listener of availabilityListeners) listener(available)
  }
  const receive = ({ detail }) => {
    if (detail?.observer !== observer || typeof detail.available !== 'boolean' || !allowsBluetooth()) return
    ++signals
    update(detail.available, true)
  }
  const unsubscribe = () => {
    if (token) ipc.request('bluetooth.unobserveAvailability', { document: token, observer }).catch(() => {})
  }
  globalThis.addEventListener('bluetooth.availability', receive)
  const stopSampling = observeChanges(async active => {
    if (!allowsBluetooth()) return update(false, false)
    const document = await bluetoothDocument()
    if (!active()) return
    if (token !== document) {
      token = document
      const registration = await ipc.request('bluetooth.observeAvailability', { document, observer })
      if (closed) return unsubscribe()
      if (registration.data?.notifications) {
        const version = signals
        const result = await ipc.request('bluetooth.getAvailability', { document })
        if (!active() || result.err) return
        if (signals === version) update(!!result.data.available, false)
        stopSampling()
        return
      }
    }
    const result = await ipc.request('bluetooth.getAvailability', { document })
    if (active() && !result.err) update(!!result.data.available, false)
  })
  return () => {
    closed = true
    stopSampling()
    globalThis.removeEventListener('bluetooth.availability', receive)
    unsubscribe()
  }
}

function observeAvailability (listener) {
  availabilityListeners.add(listener)
  stopAvailability ??= startAvailability()
  return () => {
    availabilityListeners.delete(listener)
    if (!availabilityListeners.size) {
      stopAvailability()
      stopAvailability = null
    }
  }
}

function grantsChanged () {
  globalThis.dispatchEvent(new Event('bluetooth.grantschanged'))
  grantChannel?.postMessage(null)
}

/** @typedef {{ name: 'bluetooth', deviceId?: string, filters?: BluetoothDeviceFilter[], optionalServices?: BluetoothUUIDValue[], optionalManufacturerData?: number[], acceptAllDevices?: boolean }} BluetoothPermissionDescriptor */

/** Capture a permission descriptor and read its current matching grants on demand.
 * @param {BluetoothPermissionDescriptor} descriptor
 */
function bluetoothPermissionReader (descriptor) {
  const options = {}
  if (descriptor.deviceId !== undefined) options.deviceId = String(descriptor.deviceId)
  if (descriptor.filters !== undefined) {
    if (!descriptor.filters?.[Symbol.iterator]) throw new TypeError('filters must be a sequence')
    options.filters = Array.from(descriptor.filters, normalizeDeviceFilter)
  }
  const params = { options: JSON.stringify(options) }
  return async () => {
    const bluetooth = globalThis.navigator?.bluetooth
    if (!bluetooth || !allowsBluetooth()) return { state: 'denied', devices: [] }
    const res = await requestBluetooth('bluetooth.queryPermission', params)
    if (res.err) throw maybeMakeError(res.err, bluetoothPermissionReader)
    const list = res.data.devices.map(detail => deviceFor(detail, bluetooth))
    return { state: res.data.state ?? (list.length ? 'granted' : 'prompt'), devices: list }
  }
}

/**
 * The Web Bluetooth interface for the current application document.
 */
class Bluetooth extends DeviceEventTarget {
  constructor () {
    super()
    observeServiceEvents(this)
    onObservation(this, 'availabilitychanged', () => observeAvailability(available => {
      this.dispatchEvent(new ValueEvent('availabilitychanged', { value: available }))
    }))
  }

  /** The device that caused this navigation, when supported by the navigation source.
   * @returns {BluetoothDevice|null}
   */
  get referringDevice () { return null }

  /** @type {((event: ValueEvent) => void)|null} */
  get onavailabilitychanged () { return getHandler(this, 'availabilitychanged') }
  set onavailabilitychanged (value) { setHandler(this, 'availabilitychanged', value) }

  /**
   * Open the native device chooser.
   * @param {BluetoothRequestOptions} [options]
   * @returns {Promise<BluetoothDevice>}
   */
  async requestDevice (options = {}) {
    // Spec validation (https://bluetoothcg.github.io/web-bluetooth/#dom-bluetooth-requestdevice)
    if (options == null || typeof options !== 'object') {
      throw new TypeError(
        'Failed to execute "requestDevice" on "Bluetooth": options must be an object'
      )
    }

    const { filters, optionalServices, acceptAllDevices } = options

    if (acceptAllDevices && filters !== undefined) {
      throw new TypeError(
        'Failed to execute "requestDevice" on "Bluetooth": filters may not be used with acceptAllDevices'
      )
    }

    if (!acceptAllDevices) {
      if (!Array.isArray(filters) || filters.length === 0) {
        throw new TypeError(
          'Failed to execute "requestDevice" on "Bluetooth": either filters must be non-empty or acceptAllDevices must be true'
        )
      }
    }
    if (optionalServices !== undefined && !Array.isArray(optionalServices)) throw new TypeError('optionalServices must be an array')

    const normalizedOptions = normalizeRequestDeviceOptionsForIPC(options)
    checkActivation()
    const res = await requestBluetooth('bluetooth.requestDevice', {
      options: JSON.stringify(normalizedOptions)
    })
    if (res?.err) {
      throw maybeMakeError(res.err, Bluetooth.prototype.requestDevice)
    }
    const device = deviceFor(res.data.device, this)
    grantsChanged()
    return device
  }

  /**
   * List devices granted to this application.
   * @returns {Promise<BluetoothDevice[]>}
   */
  async getDevices () {
    const res = await requestBluetooth('bluetooth.getDevices', {})
    if (res?.err) throw maybeMakeError(res.err, Bluetooth.prototype.getDevices)
    const list = Array.isArray(res?.data?.devices) ? res.data.devices : []
    return list.map(detail => deviceFor(detail, this))
  }

  /**
   * Query the Bluetooth adapter.
   * @returns {Promise<boolean>}
   */
  async getAvailability () {
    if (!allowsBluetooth()) return false
    const res = await requestBluetooth('bluetooth.getAvailability')
    if (res?.err) return false
    return !!res?.data?.available
  }
}

function installInheritedFrames () {
  const installed = new WeakSet()
  const install = element => {
    if (element?.localName !== 'iframe' || !element.isConnected) return
    const doc = element.contentDocument
    if (!doc?.documentElement || installed.has(doc) || !['about:blank', 'about:srcdoc'].includes(doc.URL.split(/[?#]/)[0])) return
    if (element.hasAttribute('sandbox') &&
        (!element.sandbox.contains('allow-scripts') || !element.sandbox.contains('allow-same-origin'))) return
    if (doc.URL === 'about:blank' && (element.hasAttribute('srcdoc') ||
        (element.getAttribute('src') && element.src !== 'about:blank'))) return
    const script = doc.createElement('script')
    script.type = 'module'
    script.src = import.meta.url
    installed.add(doc)
    doc.documentElement.appendChild(script)
  }
  const loaded = event => install(event.target)
  const observer = new MutationObserver(records => {
    for (const record of records) {
      for (const node of record.addedNodes) {
        if (node.nodeType !== 1) continue
        install(node)
        if (node.childElementCount) {
          for (const element of node.querySelectorAll('iframe')) install(element)
        }
      }
    }
  })
  document.addEventListener('load', loaded, true)
  observer.observe(document, { subtree: true, childList: true })
  for (const element of document.querySelectorAll('iframe')) install(element)
  globalThis.addEventListener('pagehide', event => {
    if (event.persisted) return
    document.removeEventListener('load', loaded, true)
    observer.disconnect()
  })
}

function installNavigatorBluetooth () {
  // If the engine already supports Web Bluetooth, don’t override it.
  if (globalThis?.navigator && 'bluetooth' in globalThis.navigator) return

  if (!globalThis.document || !bluetoothDocumentOwner()) return
  installBluetoothFrameOwner()
  installInheritedFrames()
  globalThis.addEventListener('bluetooth.documentclosed', () => {
    if (stopAvailability) {
      stopAvailability()
      stopAvailability = startAvailability()
    }
    for (const device of devices.values()) {
      endWatch(device, false)
      if (!device.gatt.connected) continue
      invalidateDevice(device)
      device.dispatchEvent(new Event('gattserverdisconnected', { bubbles: true }))
    }
    globalThis.dispatchEvent(new Event('bluetooth.grantschanged'))
  })
  if (!globalThis.BluetoothUUID) Object.defineProperty(globalThis, 'BluetoothUUID', { value: BluetoothUUID })
  if (!navigator.userActivation) {
    for (const event of ['click', 'keydown']) {
      document.addEventListener(event, e => {
        if (e.isTrusted && e.key !== 'Escape') lastActivation = performance.now()
      }, true)
    }
  }

  const bluetooth = new Bluetooth()
  if (typeof BroadcastChannel === 'function') {
    grantChannel = new BroadcastChannel('oro.bluetooth.grants')
    grantChannel.onmessage = () => globalThis.dispatchEvent(new Event('bluetooth.grantschanged'))
  }

  Object.defineProperty(globalThis.navigator, 'bluetooth', {
    configurable: true,
    enumerable: true,
    get: () => bluetooth
  })

  for (const type of [BluetoothPermissionResult, ValueEvent, BluetoothAdvertisingEvent, BluetoothManufacturerDataMap, BluetoothServiceDataMap, BluetoothRemoteGATTDescriptor]) {
    if (!globalThis[type.name]) Object.defineProperty(globalThis, type.name, { configurable: true, value: type })
  }
  if (inherited && navigator.permissions) {
    const query = navigator.permissions.query.bind(navigator.permissions)
    Object.defineProperty(navigator.permissions, 'query', {
      configurable: true,
      value: async descriptor => {
        if (descriptor?.name !== 'bluetooth') return query(descriptor)
        const read = bluetoothPermissionReader(descriptor)
        return new BluetoothPermissionResult(await read(), read)
      }
    })
  }
  globalThis.addEventListener('bluetooth.serviceschanged', ({ detail }) => {
    const device = devices.get(detail?.deviceId)
    if (device) refreshDevice(device, () => true, false)
  })
  globalThis.addEventListener('bluetooth.watchended', ({ detail }) => endWatch(devices.get(detail?.deviceId), false))
  globalThis.addEventListener('bluetooth.advertisementreceived', ({ detail }) => {
    const device = devices.get(detail?.deviceId)
    if (!device?.watchingAdvertisements) return
    const dataMap = (entries, key) => new Map((entries ?? []).map(entry => {
      const bytes = Uint8Array.from(entry.data.match(/../g) ?? [], pair => parseInt(pair, 16))
      return [entry[key], new DataView(bytes.buffer)]
    }))
    device.dispatchEvent(new BluetoothAdvertisingEvent('advertisementreceived', {
      ...detail,
      bubbles: true,
      device,
      uuids: detail.services,
      manufacturerData: dataMap(detail.manufacturerData, 'company'),
      serviceData: dataMap(detail.serviceData, 'uuid')
    }))
  })

  // Bridge native characteristic updates to instances
  globalThis.addEventListener('bluetooth.characteristicvaluechanged', (e) => {
    const { deviceId, service, characteristic, value, encoding } =
      e.detail || {}
    const ch = characteristics.get(
      keyFor(deviceId, e.detail?.serviceInstanceId ?? service, e.detail?.characteristicInstanceId ?? characteristic)
    )
    if (!ch) return

    let buf = new ArrayBuffer(0)
    if (typeof value === 'string' && encoding === 'base64') {
      const bin = atob(value)
      const arr = new Uint8Array(bin.length)
      for (let i = 0; i < bin.length; ++i) arr[i] = bin.charCodeAt(i)
      buf = arr.buffer
    }
    characteristicValues.set(ch, new DataView(buf))
    ch.dispatchEvent(new Event('characteristicvaluechanged', { bubbles: true }))
  })

  globalThis.addEventListener('bluetooth.gattserverdisconnected', (event) => {
    const device = devices.get(event.detail?.deviceId)
    if (!device) return
    invalidateDevice(device)
    device.dispatchEvent(new Event('gattserverdisconnected', { bubbles: true }))
  })
}

try {
  installNavigatorBluetooth()
  if (globalThis.document && globalThis.top?.document) {
    globalThis.top.addEventListener('oro-usb-document', installNavigatorBluetooth)
    if (globalThis.top !== globalThis) {
      globalThis.addEventListener('pagehide', () => {
        globalThis.top.removeEventListener('oro-usb-document', installNavigatorBluetooth)
      }, { once: true })
    }
  }
} catch {}

export {
  bluetoothPermissionReader,
  ValueEvent,
  BluetoothUUID,
  BluetoothAdvertisingEvent,
  BluetoothRemoteGATTDescriptor,
  Bluetooth,
  BluetoothDevice,
  BluetoothRemoteGATTServer,
  BluetoothRemoteGATTService,
  BluetoothRemoteGATTCharacteristic,
  BluetoothManufacturerDataMap,
  BluetoothServiceDataMap
}
