"""Expose one controllable BLE peripheral on a private Linux session bus."""
import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

MANAGER = "org.freedesktop.DBus.ObjectManager"
PROPERTIES = "org.freedesktop.DBus.Properties"
ADAPTER = "/org/bluez/hci0"
DEVICE = ADAPTER + "/dev_02_00_00_00_00_01"
SERVICE = DEVICE + "/service0001"
BATTERY = "0000180f-0000-1000-8000-00805f9b34fb"
LEVEL = "00002a19-0000-1000-8000-00805f9b34fb"


class Peripheral(dbus.service.Object):
    def __init__(self, bus, path, interface, properties):
        super().__init__(bus, path)
        self.interface = interface
        self.properties = properties

    @dbus.service.method(PROPERTIES, in_signature="ss", out_signature="v")
    def Get(self, interface, key):
        return self.properties[key]

    @dbus.service.method(PROPERTIES, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return self.properties

    @dbus.service.signal(PROPERTIES, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def update(self, key, value):
        self.properties[key] = value
        self.PropertiesChanged(self.interface, {key: value}, [])


class Adapter(Peripheral):
    @dbus.service.method("org.bluez.Adapter1", in_signature="a{sv}")
    def SetDiscoveryFilter(self, filters):
        pass

    @dbus.service.method("org.bluez.Adapter1")
    def StartDiscovery(self):
        self.update("Discovering", dbus.Boolean(True))

    @dbus.service.method("org.bluez.Adapter1")
    def StopDiscovery(self):
        self.update("Discovering", dbus.Boolean(False))


class Device(Peripheral):
    discovery_timer = 0

    def resolve_services(self):
        self.discovery_timer = 0
        self.update("ServicesResolved", dbus.Boolean(True))
        return False

    @dbus.service.method("org.bluez.Device1")
    def Connect(self):
        self.update("Connected", dbus.Boolean(True))
        if not self.properties["ServicesResolved"] and not self.discovery_timer:
            self.discovery_timer = GLib.timeout_add(250, self.resolve_services)

    @dbus.service.method("org.bluez.Device1")
    def Disconnect(self):
        if self.discovery_timer:
            GLib.source_remove(self.discovery_timer)
            self.discovery_timer = 0
        self.update("ServicesResolved", dbus.Boolean(False))
        self.update("Connected", dbus.Boolean(False))


class Attribute(Peripheral):
    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, options):
        return self.properties["Value"]

    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="aya{sv}")
    def WriteValue(self, value, options):
        if options.get("type") not in ("command", "request"):
            raise dbus.exceptions.DBusException("Expected write mode", name="org.bluez.Error.InvalidArguments")
        payload = dbus.ByteArray(value)
        if self.properties["Notifying"]:
            self.update("Value", payload)
        else:
            self.properties["Value"] = payload

    @dbus.service.method("org.bluez.GattCharacteristic1")
    def StartNotify(self):
        self.update("Notifying", dbus.Boolean(True))

    @dbus.service.method("org.bluez.GattCharacteristic1")
    def StopNotify(self):
        self.update("Notifying", dbus.Boolean(False))


class Descriptor(Peripheral):
    @dbus.service.method("org.bluez.GattDescriptor1", in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, options):
        return self.properties["Value"]

    @dbus.service.method("org.bluez.GattDescriptor1", in_signature="aya{sv}")
    def WriteValue(self, value, options):
        self.properties["Value"] = dbus.ByteArray(value)


class Manager(dbus.service.Object):
    @dbus.service.signal(MANAGER, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, interfaces):
        pass

    @dbus.service.signal(MANAGER, signature="oas")
    def InterfacesRemoved(self, path, interfaces):
        pass

    @dbus.service.method("computer.oro.BluetoothFixture", in_signature="sb")
    def SetAttribute(self, kind, present):
        if kind == "service":
            path = DEVICE + "/service0010"
            interface = "org.bluez.GattService1"
            properties = {"UUID": BATTERY, "Device": dbus.ObjectPath(DEVICE), "Primary": dbus.Boolean(True)}
            attribute = Peripheral
        elif kind == "characteristic":
            path = SERVICE + "/char0011"
            interface = "org.bluez.GattCharacteristic1"
            properties = {"UUID": LEVEL, "Service": dbus.ObjectPath(SERVICE),
                          "Flags": dbus.Array(["read"], signature="s"), "Value": dbus.ByteArray(b"\x11")}
            attribute = Attribute
        else:
            raise ValueError("Unknown fixture attribute")
        old = next((obj for obj in objects if obj.__dbus_object_path__ == path), None)
        if present and old is None:
            objects.append(attribute(bus, path, interface, properties))
            self.InterfacesAdded(path, {interface: properties})
        elif not present and old is not None:
            objects.remove(old)
            old.remove_from_connection()
            self.InterfacesRemoved(path, [interface])

    @dbus.service.method("computer.oro.BluetoothFixture", in_signature="b")
    def SetPowered(self, powered):
        objects[0].update("Powered", dbus.Boolean(powered))

    @dbus.service.method(MANAGER, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {obj.__dbus_object_path__: {obj.interface: obj.properties} for obj in objects
                if obj.interface not in ("org.bluez.GattService1", "org.bluez.GattCharacteristic1", "org.bluez.GattDescriptor1")
                or device.properties["ServicesResolved"]}


if __name__ == "__main__":
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = dbus.service.BusName("org.bluez", bus=bus, do_not_queue=True)
    manager = Manager(bus, "/")
    device = Device(bus, DEVICE, "org.bluez.Device1", {
        "Name": "Oro fixture", "Alias": "Oro fixture", "Address": "02:00:00:00:00:01",
        "Adapter": dbus.ObjectPath(ADAPTER), "UUIDs": dbus.Array([BATTERY], signature="s"),
        "Connected": dbus.Boolean(False), "ServicesResolved": dbus.Boolean(False), "RSSI": dbus.Int16(-45),
        "ManufacturerData": dbus.Dictionary({dbus.UInt16(1): dbus.ByteArray(b"\x01\x02"),
            dbus.UInt16(2): dbus.ByteArray(b"\x03"), dbus.UInt16(0x4c): dbus.ByteArray(b"\x02\x15")}, signature="qv"),
        "ServiceData": dbus.Dictionary({BATTERY: dbus.ByteArray(b"\x2a"),
            "0000180a-0000-1000-8000-00805f9b34fb": dbus.ByteArray(b"\x07")}, signature="sv")
    })
    objects = [
        Adapter(bus, ADAPTER, "org.bluez.Adapter1", {
            "Powered": dbus.Boolean(True), "Discovering": dbus.Boolean(False)
        }),
        Peripheral(bus, ADAPTER + "/dev_02_00_00_00_00_00", "org.bluez.Device1", {
            "Name": "Oro cached device", "Address": "02:00:00:00:00:00",
            "Adapter": dbus.ObjectPath(ADAPTER), "UUIDs": dbus.Array([BATTERY], signature="s"),
            "Connected": dbus.Boolean(False), "ServicesResolved": dbus.Boolean(False)
        }),
        device
    ]
    for path, values in ((SERVICE, (0x2a, 0x31)), (DEVICE + "/service0005", (0x42,))):
        objects.append(Peripheral(bus, path, "org.bluez.GattService1", {
            "UUID": BATTERY, "Device": dbus.ObjectPath(DEVICE), "Primary": dbus.Boolean(True)
        }))
        for offset, value in enumerate(values, 2):
            objects.append(Attribute(bus, path + "/char%04x" % offset, "org.bluez.GattCharacteristic1", {
                "UUID": LEVEL, "Service": dbus.ObjectPath(path),
                "Flags": dbus.Array(["read", "write", "write-without-response", "notify"], signature="s"),
                "Value": dbus.ByteArray(bytes([value])), "Notifying": dbus.Boolean(False)
            }))
    included = DEVICE + "/service0008"
    secondary = "7cad2a70-b5a9-42d3-aaab-d69f45091103"
    descriptor = "7cad2a70-b5a9-42d3-aaab-d69f45091104"
    objects.append(Peripheral(bus, included, "org.bluez.GattService1", {
        "UUID": secondary, "Device": dbus.ObjectPath(DEVICE), "Primary": dbus.Boolean(False)
    }))
    objects.append(Attribute(bus, included + "/char0009", "org.bluez.GattCharacteristic1", {
        "UUID": LEVEL, "Service": dbus.ObjectPath(included), "Flags": dbus.Array(["read"], signature="s"),
        "Value": dbus.ByteArray(b"\x33"), "Notifying": dbus.Boolean(False)
    }))
    for obj in list(objects):
        if obj.interface == "org.bluez.GattService1" and obj.properties["UUID"] == BATTERY:
            obj.properties["Includes"] = dbus.Array([dbus.ObjectPath(included)], signature="o")
        if obj.interface == "org.bluez.GattCharacteristic1":
            for index, uuid in enumerate((descriptor, descriptor, "00002902-0000-1000-8000-00805f9b34fb")):
                path = obj.__dbus_object_path__
                objects.append(Descriptor(bus, path + "/desc%04x" % index, "org.bluez.GattDescriptor1", {
                    "UUID": uuid, "Characteristic": dbus.ObjectPath(path), "Value": dbus.ByteArray(bytes([index]))
                }))

    def advertise():
        if objects[0].properties["Discovering"]:
            device.update("RSSI", dbus.Int16(-46 if device.properties["RSSI"] == -45 else -45))
        return True

    GLib.timeout_add(450, advertise)
    print("Private BlueZ peripheral ready", flush=True)
    GLib.MainLoop().run()
