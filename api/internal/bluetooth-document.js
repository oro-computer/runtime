/* global DOMException, MutationObserver */

/** Whether this frame uses an inherited document without packaged runtime scripts. */
export function inheritedBluetoothDocument () {
  return globalThis.top !== globalThis && ['about:blank', 'about:srcdoc'].includes(globalThis.location?.href?.split(/[?#]/)[0])
}

function permittedByDocument (doc) {
  const policy = doc.permissionsPolicy ?? doc.featurePolicy
  if (!policy?.allowsFeature || (policy.features && !policy.features().includes('bluetooth'))) return true
  return policy.allowsFeature('bluetooth')
}

function originOf (url) {
  // The URL parser can serialize Oro's registered application scheme as opaque.
  if (url.protocol === 'oro:' && url.hostname) return 'oro://' + url.host.toLowerCase()
  return url.origin === 'null' ? null : url.origin
}

function documentOrigin (win) {
  return win.origin === undefined ? originOf(win.location) : win.origin
}

function matchesOrigin (entry, origin) {
  try {
    const url = new URL(entry)
    return !url.username && !url.password && url.protocol !== 'blob:' && originOf(url) === origin
  } catch { return false }
}

/**
 * Evaluate the iframe's Bluetooth allowlist for a browser-reported document origin.
 * The ancestor chain, committed response policy and native document identity require separate checks.
 * @param {HTMLIFrameElement} element
 * @param {string} origin
 * @returns {boolean}
 */
export function bluetoothContainerAllowsOrigin (element, origin) {
  if (!origin || origin === 'null') return false
  if (element.hasAttribute('sandbox') && !element.sandbox.contains('allow-same-origin')) return false
  const parent = element.ownerDocument.defaultView
  if (!parent) return false
  const parentOrigin = documentOrigin(parent)
  if (!parentOrigin || parentOrigin === 'null') return false
  const sameOrigin = origin === parentOrigin
  const allow = element.getAttribute('allow') ?? ''
  for (const directive of allow.split(';')) {
    const [feature, ...list] = directive.split(/[\t\n\f\r ]+/).filter(Boolean)
    if (feature !== 'bluetooth') continue
    let declaredOrigin = parentOrigin
    if (!element.hasAttribute('srcdoc') && element.hasAttribute('src')) {
      try { declaredOrigin = originOf(new URL(element.getAttribute('src'), element.ownerDocument.baseURI)) } catch {}
    }
    if (!list.length) return declaredOrigin === origin
    return list.some(entry => {
      if (entry === '*') return true
      if (entry.toLowerCase() === "'self'") return sameOrigin
      if (entry.toLowerCase() === "'src'") return declaredOrigin === origin
      return matchesOrigin(entry, origin)
    })
  }
  return sameOrigin
}

/** The committed app must be reachable through same-origin ancestors. */
export function bluetoothDocumentOwner () {
  try {
    const top = globalThis.top
    if (top?.document && top.__oroUSBDocument) return top
  } catch {}
  return null
}

/** Check the calling document and each containing frame at use time. */
export function allowsBluetooth (child = globalThis) {
  try {
    while (true) {
      if (!permittedByDocument(child.document)) return false
      if (child === child.top) return true
      const parent = child.parent
      const element = child.frameElement
      if (!element?.isConnected || element.contentDocument !== child.document ||
          !bluetoothContainerAllowsOrigin(element, documentOrigin(child))) return false
      child = parent
    }
  } catch {
    return false
  }
}

const openFrame = Symbol.for('oro.bluetooth.openFrame')
let opening
let frame

/** Own child sessions in the top document so navigation can interrupt an in-flight open. */
export function installBluetoothFrameOwner () {
  if (globalThis.top !== globalThis || globalThis[openFrame]) return
  Object.defineProperty(globalThis, openFrame, { value: openSameOriginFrame })
}

async function openSameOriginFrame (source, closed) {
  const { default: ipc, maybeMakeError } = await import('../ipc.js')
  const owner = globalThis
  const child = source.defaultView
  const parentToken = owner.__oroUSBDocument
  const valid = () => {
    try {
      return child !== owner && child.top === owner && child.document === source &&
        parentToken === owner.__oroUSBDocument && allowsBluetooth(child)
    } catch { return false }
  }
  if (!valid()) throw new DOMException('Bluetooth frame is ineligible', 'SecurityError')

  const listeners = new AbortController()
  let session
  let released = false
  const observer = new MutationObserver(() => { if (!valid()) release() })
  const checkDocument = () => { if (!valid()) release() }
  const deliver = ({ detail }) => {
    if (!session || detail?.frame !== session.id) return
    if (!valid()) return release()
    child.dispatchEvent(new child.CustomEvent(detail.name, { detail: detail.detail }))
  }
  const close = token => ipc.request('bluetooth.closeFrame', { document: token }).catch(() => {})
  const release = () => {
    if (released) return
    released = true
    observer.disconnect()
    if (session) close(session.challenge ?? session.token)
    listeners.abort()
    closed()
  }
  for (let win = child; win !== owner; win = win.parent) {
    const element = win.frameElement
    observer.observe(element.ownerDocument, {
      childList: true,
      subtree: true,
      attributes: true,
      attributeFilter: ['allow', 'sandbox', 'src', 'srcdoc', 'href']
    })
    element.addEventListener('load', checkDocument, { signal: listeners.signal })
  }
  child.addEventListener('pagehide', release, { signal: listeners.signal })
  try {
    // Android WebView can omit its message object in the initial empty document.
    const ownerChannel = source.URL === 'about:blank' && !!owner.__oroBluetoothFrame && !child.__oroBluetoothFrame
    const response = await ipc.request('bluetooth.openFrame', { document: parentToken, ownerChannel })
    if (response.err) throw maybeMakeError(response.err, openSameOriginFrame)
    session = response.data
    if (released || !valid()) {
      if (released) close(session.challenge ?? session.token)
      throw new DOMException('Requesting document changed', 'AbortError')
    }
    let token = session.token
    if (ownerChannel && session.challenge) {
      token = await claimBluetoothFrame(session, listeners.signal, owner.__oroBluetoothFrame, child, valid)
      const post = body => {
        if (released || !valid()) throw new DOMException('Bluetooth frame is ineligible', 'SecurityError')
        owner.__oroBluetoothFrame.postMessage(token + ' ' + body)
      }
      return { token, release, post }
    } else if (!session.challenge) {
      owner.addEventListener('bluetooth.frameevent', deliver, { signal: listeners.signal })
    }
    const transact = (command, params, options, bytes) => {
      if (!valid() || released || !token || !/^bluetooth\.[a-z]+(?:\.[a-z]+)*$/i.test(command) ||
          command === 'bluetooth.openFrame' || command === 'bluetooth.closeFrame') {
        throw new DOMException('Bluetooth frame is ineligible', 'SecurityError')
      }
      const scoped = { ...params, document: token }
      return bytes ? ipc.write(command, scoped, bytes, options) : ipc.request(command, scoped, options)
    }
    return token ? { token, release, transact } : { ...session, release, transact }
  } catch (error) {
    release()
    throw error
  }
}

// Android authenticates the sending origin and returns the device capability
// through the WebView reply object belonging to this document.
function claimBluetoothFrame (session, signal, channel = globalThis.__oroBluetoothFrame, target = globalThis, eligible = allowsBluetooth) {
  if (!channel) throw new DOMException('Bluetooth frame channel is unavailable', 'SecurityError')
  return new Promise((resolve, reject) => {
    const timeout = setTimeout(() => reject(new DOMException('Bluetooth frame registration timed out', 'AbortError')), 5000)
    const release = () => {
      clearTimeout(timeout)
      channel.removeEventListener('message', receive)
      reject(new DOMException('Bluetooth frame closed', 'AbortError'))
    }
    const receive = event => {
      const message = JSON.parse(event.data)
      if (message.challenge === session.challenge) {
        clearTimeout(timeout)
        if (message.id === session.id && message.token) resolve(message.token)
        else reject(new DOMException('Bluetooth frame registration denied', 'SecurityError'))
      } else if (message.id === session.id && typeof message.event === 'string' && !signal.aborted && eligible()) {
        target.dispatchEvent(new target.CustomEvent(message.event, { detail: message.detail }))
      } else if (message.id === session.id && message.error && message.reply && !signal.aborted) {
        target.dispatchEvent(new target.CustomEvent('bluetooth.frameresponse', { detail: message }))
      }
    }
    channel.addEventListener('message', receive)
    if (signal.aborted) {
      release()
    } else {
      signal.addEventListener('abort', release, { once: true })
      channel.postMessage(session.challenge)
    }
  })
}

/** Resolve a Bluetooth capability scoped to this document's lifetime. */
export async function bluetoothDocument () {
  const owner = bluetoothDocumentOwner()
  if (!owner || !allowsBluetooth()) throw new DOMException('Bluetooth access is disabled in this document', 'SecurityError')
  if (owner === globalThis) return owner.__oroUSBDocument
  if (frame) return frame.token
  if (!opening) {
    const lifetime = new AbortController()
    opening = owner[openFrame](document, () => {
      lifetime.abort()
      frame = null
      globalThis.dispatchEvent(new Event('bluetooth.documentclosed'))
    }).then(async session => {
      try {
        const token = session.challenge ? await claimBluetoothFrame(session, lifetime.signal) : session.token
        if (lifetime.signal.aborted) throw new DOMException('Bluetooth frame closed', 'AbortError')
        frame = { release: session.release, token, signal: lifetime.signal, transact: session.challenge ? null : session.transact, post: session.post }
        return token
      } catch (error) {
        session.release()
        throw error
      }
    }).finally(() => { opening = null })
  }
  return opening
}

let nextRequest = 0

/** @typedef {{ responseType?: string }} BluetoothFrameRequestOptions */

/**
 * Send a Bluetooth operation from an eligible inherited document using its own session.
 * @param {string} command
 * @param {Record<string, string|number|boolean>} params
 * @param {BluetoothFrameRequestOptions} [options]
 * @param {Uint8Array} [bytes]
 * @returns {Promise<{ data?: any, err?: Error }>}
 */
export async function inheritedBluetoothRequest (command, params, options, bytes) {
  if (command === 'bluetooth.unobserveAvailability' && frame?.token !== params.document) return {}
  const token = await bluetoothDocument()
  if (params.document !== token) throw new DOMException('Bluetooth session changed', 'AbortError')
  const session = frame
  if (session.transact) {
    const result = await session.transact(command, params, options, bytes)
    if (session.signal.aborted || !allowsBluetooth()) throw new DOMException('Bluetooth session closed', 'AbortError')
    const data = result.data
    if (result.err || data == null) return { err: result.err, data }
    if (options?.responseType === 'arraybuffer') return { data: new Uint8Array(data).slice().buffer }
    return { data: JSON.parse(JSON.stringify(data)) }
  }
  const id = String(++nextRequest)
  const signal = frame.signal
  const fields = Object.fromEntries(Object.entries(params).filter(([key, value]) => key !== 'document' && value !== undefined)
    .map(([key, value]) => [key, String(value)]))
  return new Promise((resolve, reject) => {
    const cleanup = () => {
      signal.removeEventListener('abort', abort)
      globalThis.removeEventListener('bluetooth.frameresponse', receive)
    }
    const abort = () => {
      cleanup()
      reject(new DOMException('Bluetooth session closed', 'AbortError'))
    }
    const receive = ({ detail }) => {
      if (detail?.reply !== id) return
      cleanup()
      if (detail.error) return reject(new DOMException('Bluetooth frame request denied', 'SecurityError'))
      if (typeof detail.bytes === 'string') {
        resolve({ data: Uint8Array.from(detail.bytes.match(/../g) ?? [], pair => parseInt(pair, 16)).buffer })
      } else resolve(detail.result)
    }
    globalThis.addEventListener('bluetooth.frameresponse', receive)
    signal.addEventListener('abort', abort, { once: true })
    try {
      const hex = bytes ? Array.from(bytes, byte => byte.toString(16).padStart(2, '0')).join('') : ''
      const body = JSON.stringify({ id, command, params: fields, bytes: hex })
      if (token.length + 1 + body.length > 1_048_576) throw new RangeError('Bluetooth frame request exceeds one MiB')
      if (session.post) session.post(body)
      else globalThis.__oroBluetoothFrame.postMessage(token + ' ' + body)
    } catch (error) {
      cleanup()
      reject(error)
    }
  })
}

/** Release a child session immediately when its permission policy changes. */
export function checkBluetoothPolicy () {
  if (!allowsBluetooth()) {
    frame?.release()
    throw new DOMException('Bluetooth access is disabled by document policy', 'SecurityError')
  }
}
