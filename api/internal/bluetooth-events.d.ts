/**
 * Attach a Bluetooth object to its event parent, or detach it when revoked.
 * @param {EventTarget} child
 * @param {EventTarget|null} parent
 */
export function setEventParent(child: EventTarget, parent: EventTarget | null): void;
/**
 * Start observing with the first listener and stop with the last.
 * @param {EventTarget} target
 * @param {string} type
 * @param {() => (() => void)} start
 */
export function onObservation(target: EventTarget, type: string, start: () => (() => void)): void;
/** Read the current event handler attribute. @param {EventTarget} target @param {string} type */
export function getHandler(target: EventTarget, type: string): any;
/** Replace an event handler while preserving its position in the listener list. @param {EventTarget} target @param {string} type @param {Function|null} value */
export function setHandler(target: EventTarget, type: string, value: Function | null): void;
/** Event target for a characteristic and its ancestors. */
export class CharacteristicEventTarget extends EventTarget {
    set oncharacteristicvaluechanged(value: ((event: Event) => void) | null);
    /** @type {((event: Event) => void)|null} */
    get oncharacteristicvaluechanged(): ((event: Event) => void) | null;
}
/** Service lifecycle and characteristic event handlers. */
export class ServiceEventTarget extends CharacteristicEventTarget {
    set onserviceadded(value: ((event: Event) => void) | null);
    /** @type {((event: Event) => void)|null} */
    get onserviceadded(): ((event: Event) => void) | null;
    set onservicechanged(value: ((event: Event) => void) | null);
    /** @type {((event: Event) => void)|null} */
    get onservicechanged(): ((event: Event) => void) | null;
    set onserviceremoved(value: ((event: Event) => void) | null);
    /** @type {((event: Event) => void)|null} */
    get onserviceremoved(): ((event: Event) => void) | null;
}
/** Device, service and characteristic event handlers. */
export class DeviceEventTarget extends ServiceEventTarget {
    set ongattserverdisconnected(value: ((event: Event) => void) | null);
    /** @type {((event: Event) => void)|null} */
    get ongattserverdisconnected(): ((event: Event) => void) | null;
    set onadvertisementreceived(value: ((event: import("./bluetooth-web.js").BluetoothAdvertisingEvent) => void) | null);
    /** @type {((event: import('./bluetooth-web.js').BluetoothAdvertisingEvent) => void)|null} */
    get onadvertisementreceived(): ((event: import("./bluetooth-web.js").BluetoothAdvertisingEvent) => void) | null;
}
/** A change in the Bluetooth availability reported to this document. */
export class ValueEvent extends Event {
    /** @param {string} type @param {EventInit & {value?: any}} [init] */
    constructor(type: string, init?: EventInit & {
        value?: any;
    });
    get value(): any;
    #private;
}
