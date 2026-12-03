#ifndef ORO_RUNTIME_IPC_BLUETOOTH_ROUTES_H
#define ORO_RUNTIME_IPC_BLUETOOTH_ROUTES_H

#include "../ipc.hh"

namespace oro::runtime::ipc {
  bool isBluetoothDeviceRoute (const String&);
  void mapBluetoothRoutes (Router&);
}
#endif
