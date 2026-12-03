package oro.runtime.bluetooth

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.BroadcastReceiver
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattService
import android.bluetooth.BluetoothGattDescriptor

private fun BluetoothGattService.attributeId() = "${uuid}#${instanceId}"
private fun BluetoothGattCharacteristic.attributeId() = "${uuid}#${instanceId}"

private fun BluetoothGatt.serviceInstance(id: String) = services.firstOrNull {
  it.attributeId() == id
}
private fun BluetoothGattService.characteristicInstance(id: String) = characteristics.firstOrNull { it.attributeId() == id }

@SuppressLint("MissingPermission")
class BLEManager (private val context: Context) {
  private val adapter: BluetoothAdapter? = BluetoothAdapter.getDefaultAdapter()
  private val scanner get() = adapter?.bluetoothLeScanner
  private var scanning = false
  private var choosing = false
  private var watching = false
  private val descriptorTransfers = mutableMapOf<String, Pair<BluetoothGattDescriptor, Long>>()
  private val gatts = mutableMapOf<String, BluetoothGatt>()
  private val services = mutableMapOf<String, List<String>>()
  private val characteristics = mutableMapOf<String, MutableMap<String, List<String>>>()
  private val pendingChars = mutableSetOf<Pair<String, String>>()

  private val callback = object : ScanCallback() {
    override fun onScanFailed(errorCode: Int) = synchronized(this@BLEManager) {
      scanning = false
      choosing = false
      watching = false
      onScanStopped()
    }

    override fun onScanResult(callbackType: Int, result: ScanResult) {
      val dev: BluetoothDevice? = result.device
      if (dev != null) {
        val id = dev.address ?: return
        val name = result.scanRecord?.deviceName ?: dev.name ?: ""
        val services = result.scanRecord?.serviceUuids
          ?.mapNotNull { it?.uuid?.toString() }
          ?.toTypedArray()
        val record = result.scanRecord
        val manufacturerIds = mutableListOf<Int>()
        val manufacturerPayloads = mutableListOf<ByteArray>()
        if (record != null) {
          val sparse = record.manufacturerSpecificData
          for (i in 0 until sparse.size()) {
            val companyId = sparse.keyAt(i)
            val payload = sparse.valueAt(i) ?: ByteArray(0)
            manufacturerIds.add(companyId)
            manufacturerPayloads.add(payload.clone())
          }
        }
        val idsArray = if (manufacturerIds.isNotEmpty()) manufacturerIds.toIntArray() else null
        val dataArray = if (manufacturerPayloads.isNotEmpty()) manufacturerPayloads.toTypedArray() else null
        val serviceDataUuids = mutableListOf<String>()
        val servicePayloads = mutableListOf<ByteArray>()
        for ((uuid, payload) in record?.serviceData.orEmpty()) {
          serviceDataUuids.add(uuid.uuid.toString())
          servicePayloads.add(payload)
        }
        onDeviceFound(id, name, result.rssi, services, idsArray, dataArray,
          serviceDataUuids.toTypedArray(), servicePayloads.toTypedArray(), record?.txPowerLevel ?: Int.MIN_VALUE,
          appearance(record?.bytes))
      }
    }
  }

  private fun appearance(bytes: ByteArray?): Int {
    if (bytes == null) return -1
    var index = 0
    while (index < bytes.size) {
      val length = bytes[index].toInt() and 255
      if (length == 0 || index + length >= bytes.size) break
      if (length == 3 && bytes[index + 1].toInt() == 0x19) {
        return (bytes[index + 2].toInt() and 255) or ((bytes[index + 3].toInt() and 255) shl 8)
      }
      index += length + 1
    }
    return -1
  }

  fun isEnabled (): Boolean = adapter?.isEnabled ?: false

  @Synchronized fun setScanning (chooser: Boolean, enable: Boolean): Boolean {
    val needed = enable || (if (chooser) watching else choosing)
    if (needed != scanning) {
      val radio = scanner ?: return false
      try {
        if (needed) {
          val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
          radio.startScan(null, settings, callback)
        } else {
          radio.stopScan(callback)
        }
        scanning = needed
      } catch (_: RuntimeException) { return false }
    }
    if (chooser) choosing = enable else watching = enable
    return true
  }

  @Synchronized fun connect (address: String) {
    val dev = adapter?.getRemoteDevice(address) ?: run {
      onGattConnected(address, false, "Device not found")
      return
    }
    val cb = object : BluetoothGattCallback() {
      override fun onConnectionStateChange(gatt: BluetoothGatt, status: Int, newState: Int) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        if (newState == BluetoothProfile.STATE_CONNECTED) {
          gatts[address] = gatt
          onGattConnected(address, true, "")
        } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
          descriptorTransfers.remove(address)
          gatts.remove(address)
          services.remove(address)
          characteristics.remove(address)
          pendingChars.removeAll { it.first == address }
          gatt.close()
          onGattDisconnected(address, "Disconnected")
        }
      }

      override fun onServiceChanged(gatt: BluetoothGatt) = synchronized(this@BLEManager) {
        if (gatts[address] === gatt) {
          services.remove(address)
          characteristics.remove(address)
          onGattServicesChanged(address)
        }
      }

      override fun onServicesDiscovered(gatt: BluetoothGatt, status: Int) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        try {
          val devAddr = address
          val primary = gatt.services.filter { it.type == BluetoothGattService.SERVICE_TYPE_PRIMARY }
          val list = primary.map { it.attributeId() }
          services[devAddr] = list
          val charMap = mutableMapOf<String, List<String>>()
          characteristics[devAddr] = charMap
          for (svc in gatt.services) {
            val s = svc.attributeId()
            val clist = svc.characteristics.map { it.attributeId() }
            charMap[s] = clist
          }
          onServicesDiscovered(devAddr, list.toTypedArray())

          // If there are pending characteristic queries, try to satisfy them now
          val toRemove = mutableListOf<Pair<String, String>>()
          for ((dev, svc) in pendingChars) {
            if (dev == devAddr) {
              onCharacteristicsDiscovered(devAddr, svc, charMap[svc].orEmpty().toTypedArray())
              toRemove.add(Pair(dev, svc))
            }
          }
          pendingChars.removeAll(toRemove.toSet())
        } catch (_: Throwable) {}
      }

      override fun onCharacteristicRead(gatt: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        val devAddr = address
        val svc = characteristic.service.attributeId()
        val chr = characteristic.attributeId()
        val value = characteristic.value ?: ByteArray(0)
        onCharacteristicRead(devAddr, svc, chr, if (status == BluetoothGatt.GATT_SUCCESS) value else null)
      }

      override fun onCharacteristicWrite(gatt: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        val devAddr = address
        val svc = characteristic.service.attributeId()
        val chr = characteristic.attributeId()
        val ok = status == android.bluetooth.BluetoothGatt.GATT_SUCCESS
        val msg = if (ok) null else "Write failed ($status)"
        onCharacteristicWrite(devAddr, svc, chr, ok, msg)
      }

      override fun onDescriptorRead(gatt: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int) {
        completeDescriptorRead(gatt, descriptor, status, descriptor.value ?: ByteArray(0))
      }

      override fun onDescriptorRead(gatt: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int, value: ByteArray) {
        completeDescriptorRead(gatt, descriptor, status, value)
      }

      private fun completeDescriptorRead(gatt: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int, value: ByteArray) = synchronized(this@BLEManager) {
        val pending = descriptorTransfers[address]
        if (gatts[address] === gatt && pending?.first === descriptor) {
          descriptorTransfers.remove(address)
          onAttribute(address, pending.second, null, value, status)
        }
      }

      override fun onDescriptorWrite(gatt: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        val pending = descriptorTransfers[address]
        if (pending?.first === descriptor) {
          descriptorTransfers.remove(address)
          onAttribute(address, pending.second, null, null, status)
          return@synchronized
        }
        val attribute = descriptor.characteristic
        onNotificationState(address, attribute.service.attributeId(), attribute.attributeId(), status == BluetoothGatt.GATT_SUCCESS)
      }

      override fun onCharacteristicChanged(gatt: BluetoothGatt, characteristic: BluetoothGattCharacteristic) = synchronized(this@BLEManager) {
        if (gatts[address] !== gatt) return@synchronized
        val devAddr = address
        val svc = characteristic.service.attributeId()
        val chr = characteristic.attributeId()
        val value = characteristic.value ?: ByteArray(0)
        onCharacteristicChanged(devAddr, svc, chr, value)
      }
    }
    try {
      val gatt = dev.connectGatt(context, false, cb)
      if (gatt == null) onGattConnected(address, false, "Connection unavailable")
      else gatts[address] = gatt
    } catch (t: Throwable) {
      onGattConnected(address, false, t.message ?: "Connection error")
    }
  }

  @Synchronized fun disconnect (address: String) {
    descriptorTransfers.remove(address)
    val g = gatts[address]
    try { g?.disconnect() } catch (_: Throwable) {}
    try { g?.close() } catch (_: Throwable) {}
    gatts.remove(address)
    services.remove(address)
    characteristics.remove(address)
    pendingChars.removeAll { (dev, _) -> dev == address }
  }

  @Synchronized fun discoverServices (address: String) {
    try { gatts[address]?.discoverServices() } catch (_: Throwable) {}
  }

  @Synchronized fun getServices (address: String): Array<String>? {
    return services[address]?.toTypedArray()
  }

  @Synchronized fun getCharacteristics (address: String, service: String): Array<String>? {
    val cm = characteristics[address]
    return cm?.get(service)?.toTypedArray() ?: if (cm != null) emptyArray() else null
  }

  @Synchronized fun getCharacteristicPropertiesFlags (address: String, service: String): IntArray? {
    val g = gatts[address] ?: return null
    val s = g.serviceInstance(service)
    val chars = s?.characteristics ?: return null
    val flags = IntArray(chars.size)
    for (i in chars.indices) {
      try {
        flags[i] = chars[i].properties
      } catch (_: Throwable) {
        flags[i] = 0
      }
    }
    return flags
  }

  @Synchronized fun requestCharacteristics (address: String, service: String) {
    val chars = getCharacteristics(address, service)
    if (chars != null) {
      onCharacteristicsDiscovered(address, service, chars)
      return
    }
    pendingChars.add(Pair(address, service))
    discoverServices(address)
  }

  @Synchronized fun attribute(address: String, service: String, characteristic: String, descriptor: String, op: String, token: Long, bytes: ByteArray) {
    val gatt = gatts[address]
    val parent = gatt?.serviceInstance(service)
    if (gatt == null || parent == null) return onAttribute(address, token, null, null, -1)
    if (op == "includes") {
      val items = parent.includedServices.map { (if (it.type == BluetoothGattService.SERVICE_TYPE_PRIMARY) "P" else "S") + it.attributeId() }
      return onAttribute(address, token, items.toTypedArray(), null, 0)
    }
    val ch = parent.characteristicInstance(characteristic) ?: return onAttribute(address, token, null, null, -1)
    val ids = ch.descriptors.mapIndexed { index, item -> "${item.uuid}#${index}" }
    if (op == "descriptors") return onAttribute(address, token, ids.map { "D" + it }.toTypedArray(), null, 0)
    val target = ch.descriptors.getOrNull(ids.indexOf(descriptor)) ?: return onAttribute(address, token, null, null, -1)
    descriptorTransfers[address] = Pair(target, token)
    val started = try {
      if (op == "read") gatt.readDescriptor(target)
      else if (android.os.Build.VERSION.SDK_INT >= 33) gatt.writeDescriptor(target, bytes) == android.bluetooth.BluetoothStatusCodes.SUCCESS
      else {
        target.value = bytes
        gatt.writeDescriptor(target)
      }
    } catch (_: RuntimeException) { false }
    if (!started) {
      descriptorTransfers.remove(address)
      onAttribute(address, token, null, null, -2)
    }
  }

  @Synchronized fun readCharacteristic (address: String, service: String, characteristic: String) {
    val g = gatts[address] ?: return onCharacteristicRead(address, service, characteristic, null)
    val s = g.serviceInstance(service)
    val c = s?.characteristicInstance(characteristic)
    if (c == null) return onCharacteristicRead(address, service, characteristic, null)
    val started = try { g.readCharacteristic(c) } catch (_: RuntimeException) { false }
    if (!started) onCharacteristicRead(address, service, characteristic, null)
  }

  @Synchronized fun writeCharacteristic (address: String, service: String, characteristic: String, value: ByteArray, withoutResponse: Boolean) {
    val g = gatts[address] ?: return onCharacteristicWrite(address, service, characteristic, false, "Not connected")
    val s = g.serviceInstance(service)
    val c = s?.characteristicInstance(characteristic)
    if (c == null) return onCharacteristicWrite(address, service, characteristic, false, "Characteristic not found")
    try {
      c.writeType = if (withoutResponse) BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE else BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
      c.value = value
      if (!g.writeCharacteristic(c)) onCharacteristicWrite(address, service, characteristic, false, "Write failed")
    } catch (t: Throwable) {
      onCharacteristicWrite(address, service, characteristic, false, t.message ?: "Write error")
    }
  }

  @Synchronized fun setNotifications (address: String, service: String, characteristic: String, enable: Boolean) {
    val started = try {
      val gatt = gatts[address]
      val attribute = gatt?.serviceInstance(service)?.characteristicInstance(characteristic)
      val descriptor = attribute?.getDescriptor(java.util.UUID.fromString("00002902-0000-1000-8000-00805f9b34fb"))
      if (gatt == null || attribute == null || descriptor == null || !gatt.setCharacteristicNotification(attribute, enable)) {
        false
      } else {
        descriptor.value = when {
          !enable -> BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE
          (attribute.properties and BluetoothGattCharacteristic.PROPERTY_NOTIFY) != 0 -> BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
          else -> BluetoothGattDescriptor.ENABLE_INDICATION_VALUE
        }
        gatt.writeDescriptor(descriptor)
      }
    } catch (_: RuntimeException) { false }
    if (!started) onNotificationState(address, service, characteristic, false)
  }

  companion object {
    @JvmStatic external fun onAdapterAvailability(available: Boolean)
    @JvmStatic external fun onDeviceFound (id: String, name: String, rssi: Int, services: Array<String>?, manufacturerIds: IntArray?, manufacturerData: Array<ByteArray>?, serviceIds: Array<String>, serviceData: Array<ByteArray>, txPower: Int, appearance: Int)
    @JvmStatic external fun onScanStopped()
    @JvmStatic external fun onAttribute(address: String, token: Long, items: Array<String>?, value: ByteArray?, status: Int)
    @JvmStatic external fun onPermissions (request: String, allowed: Boolean)
    @JvmStatic external fun onNotificationState (id: String, service: String, characteristic: String, ok: Boolean)
    @JvmStatic external fun onGattConnected (id: String, ok: Boolean, message: String?)
    @JvmStatic external fun onGattServicesChanged (id: String)
    @JvmStatic external fun onGattDisconnected (id: String, reason: String?)
    @JvmStatic external fun onServicesDiscovered (id: String, services: Array<String>)
    @JvmStatic external fun onCharacteristicsDiscovered (id: String, service: String, characteristics: Array<String>)
    @JvmStatic external fun onCharacteristicRead (id: String, service: String, characteristic: String, value: ByteArray?)
    @JvmStatic external fun onCharacteristicWrite (id: String, service: String, characteristic: String, ok: Boolean, message: String?)
    @JvmStatic external fun onCharacteristicChanged (id: String, service: String, characteristic: String, value: ByteArray)
  }
}

object BLE {
  private var manager: BLEManager? = null
  private var observingAdapter = false
  private val adapterReceiver = object : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
      if (intent.action != BluetoothAdapter.ACTION_STATE_CHANGED) return
      if (Build.VERSION.SDK_INT >= 31 && context.checkSelfPermission(android.Manifest.permission.BLUETOOTH_CONNECT) !=
          android.content.pm.PackageManager.PERMISSION_GRANTED) return
      val current = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR)
      val previous = intent.getIntExtra(BluetoothAdapter.EXTRA_PREVIOUS_STATE, BluetoothAdapter.ERROR)
      if (current == BluetoothAdapter.ERROR || previous == BluetoothAdapter.ERROR) return
      if ((current == BluetoothAdapter.STATE_ON) != (previous == BluetoothAdapter.STATE_ON)) {
        BLEManager.onAdapterAvailability(current == BluetoothAdapter.STATE_ON)
      }
    }
  }

  @JvmStatic @Synchronized fun observeAdapter(context: Context, enable: Boolean): Boolean {
    if (enable == observingAdapter) return true
    val app = context.applicationContext
    return try {
      if (enable) {
        val filter = IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED)
        // The Bluetooth system service sends this protected broadcast from a separate UID.
        if (Build.VERSION.SDK_INT >= 33) app.registerReceiver(adapterReceiver, filter, Context.RECEIVER_EXPORTED)
        else app.registerReceiver(adapterReceiver, filter)
      } else {
        app.unregisterReceiver(adapterReceiver)
      }
      observingAdapter = enable
      true
    } catch (_: SecurityException) { false }
  }

  @JvmStatic fun ensure (context: Context) {
    if (manager == null) manager = BLEManager(context.applicationContext)
  }

  @JvmStatic fun isEnabled (context: Context): Boolean {
    ensure(context)
    return manager?.isEnabled() ?: false
  }

  @JvmStatic fun watch(context: Context, enable: Boolean): Boolean {
    ensure(context)
    return manager?.setScanning(false, enable) == true
  }

  @JvmStatic fun attribute(context: Context, address: String, service: String, characteristic: String, descriptor: String, op: String, token: Long, bytes: ByteArray) {
    ensure(context)
    manager!!.attribute(address, service, characteristic, descriptor, op, token, bytes)
  }

  @JvmStatic fun startScan (context: Context, services: Array<String>?) {
    ensure(context)
    manager?.setScanning(true, true)
  }

  @JvmStatic fun stopScan (context: Context) {
    manager?.setScanning(true, false)
  }

  @JvmStatic fun connect (context: Context, address: String) {
    ensure(context)
    manager?.connect(address)
  }

  @JvmStatic fun disconnect (context: Context, address: String) {
    ensure(context)
    manager?.disconnect(address)
  }

  @JvmStatic fun discoverServices (context: Context, address: String) {
    ensure(context)
    manager?.discoverServices(address)
  }

  @JvmStatic fun getServices (context: Context, address: String): Array<String>? {
    ensure(context)
    return manager?.getServices(address)
  }

  @JvmStatic fun requestCharacteristics (context: Context, address: String, service: String) {
    ensure(context)
    manager?.requestCharacteristics(address, service)
  }

  @JvmStatic fun getCharacteristics (context: Context, address: String, service: String): Array<String>? {
    ensure(context)
    return manager?.getCharacteristics(address, service)
  }

  @JvmStatic fun getCharacteristicPropertiesFlags (context: Context, address: String, service: String): IntArray? {
    ensure(context)
    return manager?.getCharacteristicPropertiesFlags(address, service)
  }

  @JvmStatic fun readCharacteristic (context: Context, address: String, service: String, characteristic: String) {
    ensure(context)
    manager?.readCharacteristic(address, service, characteristic)
  }

  @JvmStatic fun writeCharacteristic (context: Context, address: String, service: String, characteristic: String, value: ByteArray, withoutResponse: Boolean) {
    ensure(context)
    manager?.writeCharacteristic(address, service, characteristic, value, withoutResponse)
  }

  @JvmStatic fun setNotifications (context: Context, address: String, service: String, characteristic: String, enable: Boolean) {
    ensure(context)
    manager?.setNotifications(address, service, characteristic, enable)
  }
}
