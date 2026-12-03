type MenuItemSelection = {
  title: string
  parent: string
  state: '0'
}

/**
 * Preferred runtime detection flag for Oro Runtime.
 * Always true under Oro and intended for feature detection.
 */
declare const isOroRuntime: boolean

declare interface Window {
  addEventListener(
    type: 'menuItemSelected',
    listener: (event: CustomEvent<MenuItemSelection>) => void,
    options?: boolean | AddEventListenerOptions
  ): void
  addEventListener(
    type: 'process-error',
    listener: (event: CustomEvent<string>) => void,
    options?: boolean | AddEventListenerOptions
  ): void
  addEventListener(
    type: 'backend-exit',
    listener: (event: CustomEvent<string>) => void,
    options?: boolean | AddEventListenerOptions
  ): void
}

declare const BluetoothUUID: typeof import('oro:internal/bluetooth-uuid').BluetoothUUID

type BluetoothAdvertisingEvent = import('oro:internal/bluetooth-web').BluetoothAdvertisingEvent
declare const BluetoothAdvertisingEvent: typeof import('oro:internal/bluetooth-web').BluetoothAdvertisingEvent

type BluetoothRemoteGATTDescriptor = import('oro:internal/bluetooth-web').BluetoothRemoteGATTDescriptor
declare const BluetoothRemoteGATTDescriptor: typeof import('oro:internal/bluetooth-web').BluetoothRemoteGATTDescriptor

type BluetoothManufacturerDataMap = import('oro:internal/bluetooth-web').BluetoothManufacturerDataMap
declare const BluetoothManufacturerDataMap: typeof import('oro:internal/bluetooth-web').BluetoothManufacturerDataMap

type BluetoothServiceDataMap = import('oro:internal/bluetooth-web').BluetoothServiceDataMap
declare const BluetoothServiceDataMap: typeof import('oro:internal/bluetooth-web').BluetoothServiceDataMap

declare interface Navigator {
  readonly bluetooth?: import('oro:internal/bluetooth-web').Bluetooth
  readonly usb?: import('oro:usb').NavigatorUSB
}

declare interface WorkerNavigator {
  readonly usb?: Omit<import('oro:usb').NavigatorUSB, 'requestDevice'>
}

type BluetoothPermissionResult = import('oro:internal/permissions').BluetoothPermissionResult
declare const BluetoothPermissionResult: typeof import('oro:internal/permissions').BluetoothPermissionResult

type ValueEvent = import('oro:internal/bluetooth-events').ValueEvent
declare const ValueEvent: typeof import('oro:internal/bluetooth-events').ValueEvent

declare interface Permissions {
  query(
    descriptor: import('oro:internal/bluetooth-web').BluetoothPermissionDescriptor
  ): Promise<import('oro:internal/permissions').BluetoothPermissionResult>
  query(
    descriptor: { name: 'usb' } & Pick<import('oro:usb').USBDeviceRequestOptions, 'filters' | 'exclusionFilters'>
  ): Promise<PermissionStatus & { readonly devices: readonly import('oro:usb').USBDevice[] }>
}
