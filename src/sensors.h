// RemeyMonitor: what every sensor reader hands to the window.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

// Order on screen: by importance.
enum class Group { Cpu, Gpu, Memory, Disk, Board, Network };

// Order inside a device, most important first.
enum class Rank { Temperature, Power, Load, Clock, Voltage, Fan, Capacity, Health, Speed };

// Gigabyte is 1024^3 bytes and MegabytePerSecond is 10^6 bytes a second.
enum class Unit { Celsius, Watt, Percent, Megahertz, Volt, Rpm, Gigabyte, Terabyte, MegabytePerSecond, Hours };

struct Sensor {
    Group group;
    std::wstring device;  // the heading it appears under, e.g. "AMD Ryzen 9 9950X"; the same text for one device
    std::wstring name;    // shown to the user, in Romanian with diacritics, e.g. "Temperatură (Tctl)"
    Unit unit;
    Rank rank;
    bool detail = false;  // shown only when the device is expanded (per core, per thread and other long lists)
    double value = NAN;   // NAN when it cannot be read right now; never a stale or invented number
};

// A reader of one family of sensors. All calls come from one sampling thread.
class Provider {
public:
    virtual ~Provider() = default;
    // Called once. Appends the sensors this reader has to the list and remembers their indices.
    // Appends nothing for hardware it cannot find or read. Must not throw.
    virtual void Open(std::vector<Sensor> &list) = 0;
    // Called every 1-2 seconds. Writes only the values of its own sensors. Slow sources keep their
    // own, longer interval and leave the last value in place between polls. Must not throw.
    virtual void Read(std::vector<Sensor> &list) = 0;
    // One short Romanian line when something that should work does not, else empty.
    virtual std::wstring Problem() const { return std::wstring(); }
};

std::unique_ptr<Provider> MakeSystemProvider();   // processor load, clock and power; memory use; network
std::unique_ptr<Provider> MakeStorageProvider();  // drive temperatures and health
std::unique_ptr<Provider> MakeGpuProvider();      // AMD graphics, through the driver's own library
std::unique_ptr<Provider> MakeChipProvider();     // PawnIO: processor temperatures, board fans and voltages, DIMM temperatures
