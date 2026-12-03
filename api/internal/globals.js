import Promise from './promise.js'

/**
 * Symbolic global registry
 * @ignore
 */
export class GlobalsRegistry {
  get global () {
    return globalThis ?? this
  }

  symbol (name) {
    return Symbol.for(`oro.runtime.global.${name}`)
  }

  register (name, value) {
    this.global[this.symbol(name)] = value
    return value
  }

  get (name) {
    return this.global[this.symbol(name)] ?? null
  }
}

const registry = getTopRegistry()
if (registry.global === globalThis) {
  const resolvers = Promise.withResolvers()
  registry.register('RuntimeReadyPromiseResolvers', resolvers)
  registry.register('RuntimeReadyPromise', resolvers.promise)
}

function getTopRegistry () {
  try {
    if (globalThis.top?.__globals) {
      return globalThis.top?.__globals
    }
  } catch {}

  try {
    if (globalThis.__globals) {
      return globalThis.__globals
    }
  } catch {}

  return new GlobalsRegistry()
}

/**
 * Gets a runtime global value by name.
 * @ignore
 * @param {string} name
 * @return {any|null}
 */
export function get (name) {
  return registry.get(name) ?? null
}

export default registry
