// OTA over Modbus RTU (device side: FC 0x41/0x42/0x43/0x44/0x45).
//
// The gateway uploads a raw firmware image to one device, then the device
// reboots into its bootloader which copies Slot B to Slot A and jumps.
// Only one transfer may run at a time: it owns the serial port while flashing.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "serial.h"

enum OtaState {
  kOtaIdle = 0,
  kOtaQueued = 1,    // request accepted, waiting for the collector thread
  kOtaFlashing = 2,  // transfer in progress
  kOtaDone = 3,
  kOtaFailed = 4,
};

std::string ota_state_name(int state);

struct OtaStatus {
  std::atomic<int> state{kOtaIdle};
  std::atomic<size_t> done{0};
  std::atomic<size_t> total{0};
  std::atomic<int> code{0};  // last device status code (diagnostics)

  mutable std::mutex mu;
  std::string device;   // target device id
  std::string path;     // pending image file (empty when nothing is queued)
  std::string message;  // human readable detail
  int slave = 0;

  bool busy() const {
    const int s = state.load();
    return s == kOtaQueued || s == kOtaFlashing;
  }
};

// Blocking transfer on an already-open port. Updates st->done as it goes.
// Returns true when the device accepted BEGIN + every DATA chunk + FINISH.
bool ota_transfer(Serial& port, int slave, const std::vector<uint8_t>& image, OtaStatus* st,
                  std::string* err);
