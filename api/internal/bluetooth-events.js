/* global EventTarget */
// Detached DOM nodes provide the Bluetooth tree with the platform's event dispatch algorithm.
const nodes = new WeakMap()
const owners = new WeakMap()
const listeners = new WeakMap()
const handlers = new WeakMap()
const observed = new WeakMap()

/**
 * Attach a Bluetooth object to its event parent, or detach it when revoked.
 * @param {EventTarget} child
 * @param {EventTarget|null} parent
 */
export function setEventParent (child, parent) {
  const node = nodes.get(child)
  if (parent) nodes.get(parent).appendChild(node)
  else node.remove()
}

/**
 * Start observing with the first listener and stop with the last.
 * @param {EventTarget} target
 * @param {string} type
 * @param {() => (() => void)} start
 */
export function onObservation (target, type, start) {
  if (!observed.has(target)) observed.set(target, new Map())
  observed.get(target).set(type, { start, stop: null, count: 0 })
}

const targetOf = Object.getOwnPropertyDescriptor(Event.prototype, 'target').get
const currentTargetOf = Object.getOwnPropertyDescriptor(Event.prototype, 'currentTarget').get
const pathOf = Event.prototype.composedPath
const mapped = node => owners.get(node) ?? node
const eventProperties = {
  target: { configurable: true, get () { return mapped(targetOf.call(this)) } },
  srcElement: { configurable: true, get () { return this.target } },
  currentTarget: { configurable: true, get () { return mapped(currentTargetOf.call(this)) } },
  composedPath: { configurable: true, value () { return pathOf.call(this).map(mapped) } }
}

/** Event target for a characteristic and its ancestors. */
export class CharacteristicEventTarget extends EventTarget {
  constructor () {
    super()
    const node = document.createElement('span')
    nodes.set(this, node)
    owners.set(node, this)
    listeners.set(this, new Set())
    handlers.set(this, new Map())
  }

  /** @param {string} type @param {EventListenerOrEventListenerObject|null} callback @param {boolean|AddEventListenerOptions} [options] */
  addEventListener (type, callback, options = {}) {
    if (callback == null || options?.signal?.aborted) return
    const capture = typeof options === 'boolean' ? options : !!options?.capture
    const entries = listeners.get(this)
    for (const entry of entries) {
      if (entry.type === type && entry.callback === callback && entry.capture === capture) return
    }
    const remove = () => this.removeEventListener(type, callback, capture)
    const once = !!options?.once
    const listener = event => {
      if (once) remove()
      if (typeof callback === 'function') callback.call(this, event)
      else callback.handleEvent(event)
    }
    nodes.get(this).addEventListener(type, listener, { capture, passive: !!options?.passive })
    const signal = options?.signal
    entries.add({ type, callback, capture, listener, signal, remove })
    signal?.addEventListener('abort', remove, { once: true })
    const observer = observed.get(this)?.get(type)
    if (observer && ++observer.count === 1) observer.stop = observer.start()
  }

  /** @param {string} type @param {EventListenerOrEventListenerObject|null} callback @param {boolean|EventListenerOptions} [options] */
  removeEventListener (type, callback, options = {}) {
    const capture = typeof options === 'boolean' ? options : !!options?.capture
    const entries = listeners.get(this)
    for (const entry of entries) {
      if (entry.type !== type || entry.callback !== callback || entry.capture !== capture) continue
      nodes.get(this).removeEventListener(type, entry.listener, capture)
      entry.signal?.removeEventListener('abort', entry.remove)
      entries.delete(entry)
      const observer = observed.get(this)?.get(type)
      if (observer && --observer.count === 0) {
        observer.stop?.()
        observer.stop = null
      }
      return
    }
  }

  /** @param {Event} event @returns {boolean} */
  dispatchEvent (event) {
    Object.defineProperties(event, eventProperties)
    return nodes.get(this).dispatchEvent(event)
  }

  /** @type {((event: Event) => void)|null} */
  get oncharacteristicvaluechanged () { return getHandler(this, 'characteristicvaluechanged') }
  set oncharacteristicvaluechanged (value) { setHandler(this, 'characteristicvaluechanged', value) }
}

/** Read the current event handler attribute. @param {EventTarget} target @param {string} type */
export function getHandler (target, type) { return handlers.get(target).get(type)?.value ?? null }

/** Replace an event handler while preserving its position in the listener list. @param {EventTarget} target @param {string} type @param {Function|null} value */
export function setHandler (target, type, value) {
  const entries = handlers.get(target)
  const entry = entries.get(type)
  if (typeof value === 'function') {
    if (entry) entry.value = value
    else {
      const handler = { value, listener: event => handler.value.call(target, event) }
      entries.set(type, handler)
      target.addEventListener(type, handler.listener)
    }
  } else if (entry) {
    target.removeEventListener(type, entry.listener)
    entries.delete(type)
  }
}

/** Service lifecycle and characteristic event handlers. */
export class ServiceEventTarget extends CharacteristicEventTarget {
  /** @type {((event: Event) => void)|null} */
  get onserviceadded () { return getHandler(this, 'serviceadded') }
  set onserviceadded (value) { setHandler(this, 'serviceadded', value) }

  /** @type {((event: Event) => void)|null} */
  get onservicechanged () { return getHandler(this, 'servicechanged') }
  set onservicechanged (value) { setHandler(this, 'servicechanged', value) }

  /** @type {((event: Event) => void)|null} */
  get onserviceremoved () { return getHandler(this, 'serviceremoved') }
  set onserviceremoved (value) { setHandler(this, 'serviceremoved', value) }
}

/** Device, service and characteristic event handlers. */
export class DeviceEventTarget extends ServiceEventTarget {
  /** @type {((event: Event) => void)|null} */
  get ongattserverdisconnected () { return getHandler(this, 'gattserverdisconnected') }
  set ongattserverdisconnected (value) { setHandler(this, 'gattserverdisconnected', value) }

  /** @type {((event: import('./bluetooth-web.js').BluetoothAdvertisingEvent) => void)|null} */
  get onadvertisementreceived () { return getHandler(this, 'advertisementreceived') }
  set onadvertisementreceived (value) { setHandler(this, 'advertisementreceived', value) }
}

/** A change in the Bluetooth availability reported to this document. */
export class ValueEvent extends Event {
  #value

  /** @param {string} type @param {EventInit & {value?: any}} [init] */
  constructor (type, init = {}) {
    super(type, init)
    this.#value = init.value ?? null
  }

  get value () { return this.#value }
}
