// Runs in both the packaged app and the loopback reference page.
async function probeChild (url, expectedOrigin, allow, inspectContainer) {
  const frame = document.createElement('iframe')
  if (allow !== null) frame.allow = allow
  frame.src = url
  try {
    const report = await new Promise((resolve, reject) => {
      const timeout = setTimeout(() => {
        window.removeEventListener('message', receive)
        reject(new Error('Frame did not report its result for ' + url))
      }, 10000)
      function receive (event) {
        if (event.source !== frame.contentWindow || event.origin !== expectedOrigin ||
            event.data?.check !== 'bluetooth-delegation') return
        clearTimeout(timeout)
        window.removeEventListener('message', receive)
        resolve(event)
      }
      window.addEventListener('message', receive)
      document.body.append(frame)
    })
    return { actual: report.data.result, container: inspectContainer?.(frame, report.origin) }
  } finally {
    frame.remove()
  }
}

export async function probeBluetooth () {
  if (!navigator.bluetooth) return 'unavailable'
  if (typeof navigator.bluetooth.getDevices !== 'function') return 'getDevices unavailable'
  try {
    await navigator.bluetooth.getDevices()
    return 'allowed'
  } catch (error) {
    return error.name
  }
}

export async function reportFrame (grandchildOrigin) {
  const url = new URL(window.location.href)
  const parentOrigin = url.searchParams.get('parent')
  let result
  if (url.searchParams.has('nested')) {
    const grandchild = new URL('/child', grandchildOrigin)
    grandchild.searchParams.set('parent', window.location.origin)
    result = (await probeChild(grandchild, grandchildOrigin, 'bluetooth ' + grandchildOrigin)).actual
  } else {
    result = await probeBluetooth()
  }
  window.parent.postMessage({ check: 'bluetooth-delegation', result }, parentOrigin)
}

export async function runDelegationCases (first, second, inspectContainer) {
  const parent = globalThis.origin
  const child = new URL('/child', second)
  child.searchParams.set('parent', parent)
  const redirect = new URL('/redirect', first)
  redirect.searchParams.set('parent', parent)
  const nested = new URL(child)
  nested.searchParams.set('nested', '1')
  const changing = new URL(child)
  changing.pathname = '/changing-policy'
  const withPolicy = (url, policy) => {
    const target = new URL(url)
    target.searchParams.set('policy', policy)
    return target
  }
  const cases = [
    ['default cross-origin policy', child, null, false],
    ['explicit child origin', child, 'bluetooth ' + second, true],
    ['another port', child, 'bluetooth ' + first, false],
    ['child response denies Bluetooth', withPolicy(child, 'deny'), 'bluetooth ' + second, false, true],
    ['child report-only response', withPolicy(child, 'report-only'), 'bluetooth ' + second, true],
    ['redirect outside declared src', redirect, 'bluetooth', false],
    ['redirect to explicitly allowed origin', redirect, 'bluetooth ' + second, true],
    ['first response at the same URL permits Bluetooth', changing, 'bluetooth ' + second, true],
    ['next response at the same URL denies Bluetooth', changing, 'bluetooth ' + second, false, true],
    ['nested delegation', nested, 'bluetooth ' + second, true],
    ['intermediate response restricts descendants', withPolicy(nested, 'self'), 'bluetooth ' + second, false, true]
  ]
  const results = []
  for (const [name, url, allow, expected, expectedContainer = expected] of cases) {
    const result = await probeChild(url, second, allow, inspectContainer)
    results.push({ name, expected, expectedContainer, ...result })
  }
  return results
}
