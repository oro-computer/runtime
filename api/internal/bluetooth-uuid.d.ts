/** Resolve Bluetooth SIG assigned numbers and names to canonical UUIDs. */
export class BluetoothUUID {
    /** @param {number} alias @returns {string} */
    static canonicalUUID(alias: number): string;
    /** @param {string|number} value @returns {string} */
    static getService(value: string | number): string;
    /** @param {string|number} value @returns {string} */
    static getCharacteristic(value: string | number): string;
    /** @param {string|number} value @returns {string} */
    static getDescriptor(value: string | number): string;
}
