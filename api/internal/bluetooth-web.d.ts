export type BluetoothPermissionDescriptor = {
    name: "bluetooth";
    deviceId?: string;
    filters?: BluetoothDeviceFilter[];
    optionalServices?: BluetoothUUIDValue[];
    optionalManufacturerData?: number[];
    acceptAllDevices?: boolean;
};
export type BluetoothUUIDValue = string | number;
export type BluetoothDataFilter = {
    dataPrefix?: BufferSource | number[];
    mask?: BufferSource | number[];
    dataMask?: BufferSource | number[];
};
export type BluetoothDeviceFilter = {
    services?: BluetoothUUIDValue[];
    name?: string;
    namePrefix?: string;
    manufacturerData?: (BluetoothDataFilter & {
        companyIdentifier: number;
    })[];
    serviceData?: (BluetoothDataFilter & {
        service: BluetoothUUIDValue;
    })[];
};
export type BluetoothRequestOptions = {
    acceptAllDevices?: boolean;
    filters?: BluetoothDeviceFilter[];
    exclusionFilters?: BluetoothDeviceFilter[];
    optionalServices?: BluetoothUUIDValue[];
    optionalManufacturerData?: number[];
    servicesMatch?: "all" | "any";
    timeoutMs?: number;
};
export type WatchAdvertisementsOptions = {
    signal?: AbortSignal;
};
export type BluetoothAdvertisingEventInit = {
    device: BluetoothDevice;
    uuids?: BluetoothUUIDValue[];
    name?: string;
    appearance?: number;
    txPower?: number;
    rssi?: number;
    manufacturerData?: Iterable<[number, BufferSource]>;
    serviceData?: Iterable<[BluetoothUUIDValue, BufferSource]>;
} & EventInit;
/** @typedef {{ name: 'bluetooth', deviceId?: string, filters?: BluetoothDeviceFilter[], optionalServices?: BluetoothUUIDValue[], optionalManufacturerData?: number[], acceptAllDevices?: boolean }} BluetoothPermissionDescriptor */
/** Capture a permission descriptor and read its current matching grants on demand.
 * @param {BluetoothPermissionDescriptor} descriptor
 */
export function bluetoothPermissionReader(descriptor: BluetoothPermissionDescriptor): () => Promise<{
    state: any;
    devices: any;
}>;
import { ValueEvent } from './bluetooth-events.js';
import { BluetoothUUID } from './bluetooth-uuid.js';
/**
 * @typedef {{ signal?: AbortSignal }} WatchAdvertisementsOptions
 * @typedef {{ device: BluetoothDevice, uuids?: BluetoothUUIDValue[], name?: string, appearance?: number, txPower?: number, rssi?: number, manufacturerData?: Iterable<[number, BufferSource]>, serviceData?: Iterable<[BluetoothUUIDValue, BufferSource]> } & EventInit} BluetoothAdvertisingEventInit
 */
/** An advertisement received from a granted device. */
export class BluetoothAdvertisingEvent extends Event {
    /**
     * @param {string} type
     * @param {BluetoothAdvertisingEventInit} init
     */
    constructor(type: string, init: BluetoothAdvertisingEventInit);
    get device(): BluetoothDevice;
    get uuids(): readonly string[];
    /** @returns {string|null} */
    get name(): string | null;
    /** @returns {number|null} */
    get appearance(): number | null;
    /** @returns {number|null} */
    get txPower(): number | null;
    /** @returns {number|null} */
    get rssi(): number | null;
    get manufacturerData(): BluetoothManufacturerDataMap;
    get serviceData(): BluetoothServiceDataMap;
    #private;
}
/** A GATT descriptor belonging to a single characteristic instance. */
export class BluetoothRemoteGATTDescriptor {
    /**
     * @param {BluetoothRemoteGATTCharacteristic} characteristic
     * @param {string} uuid
     */
    constructor(characteristic: BluetoothRemoteGATTCharacteristic, uuid: string);
    get characteristic(): BluetoothRemoteGATTCharacteristic;
    get uuid(): string;
    get value(): DataView<ArrayBufferLike>;
    /**
     * Read the current descriptor value.
     * @returns {Promise<DataView>}
     */
    readValue(): Promise<DataView>;
    /**
     * Write a descriptor and retain its acknowledged value.
     * @param {BufferSource} value
     * @returns {Promise<void>}
     */
    writeValue(value: BufferSource): Promise<void>;
    #private;
}
/**
 * The Web Bluetooth interface for the current application document.
 */
export class Bluetooth extends DeviceEventTarget {
    /** The device that caused this navigation, when supported by the navigation source.
     * @returns {BluetoothDevice|null}
     */
    get referringDevice(): BluetoothDevice | null;
    set onavailabilitychanged(value: ((event: ValueEvent) => void) | null);
    /** @type {((event: ValueEvent) => void)|null} */
    get onavailabilitychanged(): ((event: ValueEvent) => void) | null;
    /**
     * Open the native device chooser.
     * @param {BluetoothRequestOptions} [options]
     * @returns {Promise<BluetoothDevice>}
     */
    requestDevice(options?: BluetoothRequestOptions): Promise<BluetoothDevice>;
    /**
     * List devices granted to this application.
     * @returns {Promise<BluetoothDevice[]>}
     */
    getDevices(): Promise<BluetoothDevice[]>;
    /**
     * Query the Bluetooth adapter.
     * @returns {Promise<boolean>}
     */
    getAvailability(): Promise<boolean>;
}
/**
 * A device granted to this application. A lost connection dispatches gattserverdisconnected.
 */
export class BluetoothDevice extends DeviceEventTarget {
    /**
     * @param {object} [options]
     * @param {string} [options.id]
     * @param {string} [options.name]
     * @param {string[]} [options.services]
     * @param {any} [options.manufacturerData]
     */
    constructor({ id, name, services, manufacturerData }?: {
        id?: string;
        name?: string;
        services?: string[];
        manufacturerData?: any;
    });
    id: string;
    name: string;
    gatt: BluetoothRemoteGATTServer;
    gattServer: BluetoothRemoteGATTServer;
    uuids: string[];
    manufacturerData: BluetoothManufacturerDataMap;
    /** Whether the runtime is watching this device's advertisements. @returns {boolean} */
    get watchingAdvertisements(): boolean;
    /**
     * Receive advertisements from this device until aborted or forgotten.
     * @param {WatchAdvertisementsOptions} [options]
     * @returns {Promise<void>}
     */
    watchAdvertisements({ signal }?: WatchAdvertisementsOptions): Promise<void>;
    /**
     * Revoke this device grant.
     * @returns {Promise<void>}
     */
    forget(): Promise<void>;
}
/**
 * The GATT connection for a granted device.
 */
export class BluetoothRemoteGATTServer extends EventTarget {
    constructor(device: any);
    device: any;
    connected: boolean;
    _generation: number;
    _services: Map<any, any>;
    /**
     * Connect to the remote GATT server.
     * @returns {Promise<BluetoothRemoteGATTServer>}
     */
    connect(): Promise<BluetoothRemoteGATTServer>;
    /**
     * Release this document’s connection.
     * @returns {void}
     */
    disconnect(): void;
    /**
     * Look up a granted primary service.
     * @param {BluetoothUUIDValue} uuid
     * @returns {Promise<BluetoothRemoteGATTService>}
     */
    getPrimaryService(uuid: BluetoothUUIDValue): Promise<BluetoothRemoteGATTService>;
    /**
     * List granted primary services.
     * @param {BluetoothUUIDValue} [uuid]
     * @returns {Promise<BluetoothRemoteGATTService[]>}
     */
    getPrimaryServices(uuid?: BluetoothUUIDValue): Promise<BluetoothRemoteGATTService[]>;
}
/**
 * A primary GATT service on a connected device.
 */
export class BluetoothRemoteGATTService extends ServiceEventTarget {
    constructor(server: any, uuid: any, primary?: boolean);
    device: any;
    uuid: string;
    isPrimary: boolean;
    _generation: any;
    /**
     * Discover the services directly included by this service.
     * @param {BluetoothUUIDValue} [uuid]
     * @returns {Promise<BluetoothRemoteGATTService[]>}
     */
    getIncludedServices(uuid?: BluetoothUUIDValue): Promise<BluetoothRemoteGATTService[]>;
    /**
     * Discover the first directly included service of the given type.
     * @param {BluetoothUUIDValue} uuid
     * @returns {Promise<BluetoothRemoteGATTService>}
     */
    getIncludedService(uuid: BluetoothUUIDValue): Promise<BluetoothRemoteGATTService>;
    /**
     * Look up a characteristic.
     * @param {BluetoothUUIDValue} uuid
     * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
     */
    getCharacteristic(uuid: BluetoothUUIDValue): Promise<BluetoothRemoteGATTCharacteristic>;
    /**
     * List matching characteristics.
     * @param {BluetoothUUIDValue} [uuid]
     * @returns {Promise<BluetoothRemoteGATTCharacteristic[]>}
     */
    getCharacteristics(uuid?: BluetoothUUIDValue): Promise<BluetoothRemoteGATTCharacteristic[]>;
}
/**
 * A remote characteristic. Notifications update its value and dispatch characteristicvaluechanged.
 */
export class BluetoothRemoteGATTCharacteristic extends CharacteristicEventTarget {
    constructor(service: any, uuid: any);
    service: any;
    uuid: string;
    properties: Readonly<{
        broadcast: false;
        read: false;
        writeWithoutResponse: false;
        write: false;
        notify: false;
        indicate: false;
        authenticatedSignedWrites: false;
        reliableWrite: false;
        writableAuxiliaries: false;
    }>;
    /** Most recently read or notified value. @returns {DataView|null} */
    get value(): DataView | null;
    /**
     * Discover matching descriptors on this characteristic.
     * @param {BluetoothUUIDValue} [uuid]
     * @returns {Promise<BluetoothRemoteGATTDescriptor[]>}
     */
    getDescriptors(uuid?: BluetoothUUIDValue): Promise<BluetoothRemoteGATTDescriptor[]>;
    /**
     * Discover the first descriptor of the given type.
     * @param {BluetoothUUIDValue} uuid
     * @returns {Promise<BluetoothRemoteGATTDescriptor>}
     */
    getDescriptor(uuid: BluetoothUUIDValue): Promise<BluetoothRemoteGATTDescriptor>;
    /**
     * Read the current characteristic value.
     * @returns {Promise<DataView>}
     */
    readValue(): Promise<DataView>;
    /**
     * Write a characteristic value.
     * @param {BufferSource} value
     * @returns {Promise<void>}
     */
    writeValue(value: BufferSource): Promise<void>;
    /**
     * @param {BufferSource} value
     * @returns {Promise<void>}
     */
    writeValueWithResponse(value: BufferSource): Promise<void>;
    /**
     * @param {BufferSource} value
     * @returns {Promise<void>}
     */
    writeValueWithoutResponse(value: BufferSource): Promise<void>;
    /**
     * Subscribe to characteristic updates.
     * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
     */
    startNotifications(): Promise<BluetoothRemoteGATTCharacteristic>;
    /**
     * Unsubscribe from characteristic updates.
     * @returns {Promise<BluetoothRemoteGATTCharacteristic>}
     */
    stopNotifications(): Promise<BluetoothRemoteGATTCharacteristic>;
}
/**
 * Manufacturer identifiers and their advertised byte values.
 * @extends {BluetoothDataMap<number>}
 */
export class BluetoothManufacturerDataMap extends BluetoothDataMap<number> {
    /** @param {Iterable<[K, DataView]>} [entries] */
    constructor(entries?: Iterable<[number, DataView<ArrayBufferLike>]>);
    get(key: any): DataView<ArrayBufferLike>;
    has(key: any): boolean;
}
/**
 * Service UUIDs and their advertised byte values.
 * @extends {BluetoothDataMap<string>}
 */
export class BluetoothServiceDataMap extends BluetoothDataMap<string> {
    /** @param {Iterable<[K, DataView]>} [entries] */
    constructor(entries?: Iterable<[string, DataView<ArrayBufferLike>]>);
}
import { DeviceEventTarget } from './bluetooth-events.js';
import { ServiceEventTarget } from './bluetooth-events.js';
import { CharacteristicEventTarget } from './bluetooth-events.js';
/** @template K */
declare class BluetoothDataMap<K> {
    /** @param {Iterable<[K, DataView]>} [entries] */
    constructor(entries?: Iterable<[K, DataView]>);
    get size(): number;
    /** @param {K} key */
    get(key: K): DataView<ArrayBufferLike>;
    /** @param {K} key */
    has(key: K): boolean;
    entries(): MapIterator<[K, DataView<ArrayBufferLike>]>;
    keys(): MapIterator<K>;
    values(): MapIterator<DataView<ArrayBufferLike>>;
    /**
     * @param {(value: DataView, key: K, map: BluetoothDataMap<K>) => void} callback
     * @param {unknown} [thisArg]
     */
    forEach(callback: (value: DataView, key: K, map: BluetoothDataMap<K>) => void, thisArg?: unknown): void;
    [Symbol.iterator](): MapIterator<[K, DataView<ArrayBufferLike>]>;
    #private;
}
export { ValueEvent, BluetoothUUID };
