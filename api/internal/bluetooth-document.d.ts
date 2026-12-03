/** Whether this frame uses an inherited document without packaged runtime scripts. */
export function inheritedBluetoothDocument(): boolean;
/**
 * Evaluate the iframe's Bluetooth allowlist for a browser-reported document origin.
 * The ancestor chain, committed response policy and native document identity require separate checks.
 * @param {HTMLIFrameElement} element
 * @param {string} origin
 * @returns {boolean}
 */
export function bluetoothContainerAllowsOrigin(element: HTMLIFrameElement, origin: string): boolean;
/** The committed app must be reachable through same-origin ancestors. */
export function bluetoothDocumentOwner(): Window;
/** Check the calling document and each containing frame at use time. */
export function allowsBluetooth(child?: typeof globalThis): boolean;
/** Own child sessions in the top document so navigation can interrupt an in-flight open. */
export function installBluetoothFrameOwner(): void;
/** Resolve a Bluetooth capability scoped to this document's lifetime. */
export function bluetoothDocument(): Promise<any>;
/** @typedef {{ responseType?: string }} BluetoothFrameRequestOptions */
/**
 * Send a Bluetooth operation from an eligible inherited document using its own session.
 * @param {string} command
 * @param {Record<string, string|number|boolean>} params
 * @param {BluetoothFrameRequestOptions} [options]
 * @param {Uint8Array} [bytes]
 * @returns {Promise<{ data?: any, err?: Error }>}
 */
export function inheritedBluetoothRequest(command: string, params: Record<string, string | number | boolean>, options?: BluetoothFrameRequestOptions, bytes?: Uint8Array): Promise<{
    data?: any;
    err?: Error;
}>;
/** Release a child session immediately when its permission policy changes. */
export function checkBluetoothPolicy(): void;
export type BluetoothFrameRequestOptions = {
    responseType?: string;
};
