// Processor, memory and network. Everything here is a documented Windows interface that works without admin.
#include "sensors.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <emi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <process.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "pdh.lib")

namespace {

// GUID_DEVICE_ENERGY_METER, spelled out so that no other file has to instantiate it.
const GUID kEnergyMeter = {0x45bd8344, 0x7ed6, 0x49cf, {0xa4, 0x40, 0xc2, 0x76, 0xc9, 0x33, 0xb0, 0x53}};

// A rate over a shorter interval than this is mostly timer noise.
constexpr double kMinSeconds = 0.2;

double Seconds() {
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(frequency.QuadPart);
}

int Add(std::vector<Sensor> &list, Group group, const std::wstring &device, const std::wstring &name, Unit unit,
        Rank rank, bool detail = false) {
    list.push_back(Sensor{group, device, name, unit, rank, detail});
    return static_cast<int>(list.size()) - 1;
}

void Set(std::vector<Sensor> &list, int index, double value) {
    if (index >= 0 && static_cast<size_t>(index) < list.size()) list[index].value = value;
}

std::wstring ProcessorName() {
    wchar_t text[256] = {};
    DWORD size = sizeof(text) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS)
        return L"Procesor";
    std::wstring name = text;
    while (!name.empty() && name.back() == L' ') name.pop_back();
    return name.empty() ? L"Procesor" : name;
}

// The RAPL counters that the Windows processor driver publishes through the Energy Meter Interface.
// The driver now and then holds a measurement request for about a second, so a thread of its own asks
// and Read() waits for it only briefly.
class EnergyMeter {
public:
    EnergyMeter() = default;
    EnergyMeter(const EnergyMeter &) = delete;
    EnergyMeter &operator=(const EnergyMeter &) = delete;
    ~EnergyMeter() {
        if (thread_) {
            SetEvent(stop_);
            WaitForSingleObject(thread_, INFINITE);
            CloseHandle(thread_);
        }
        for (HANDLE event : {stop_, wake_, ready_})
            if (event) CloseHandle(event);
        for (const Device &device : devices_) CloseHandle(device.handle);
    }

    // Returns false when there is a meter but it cannot be sampled.
    bool Open() {
        ULONG length = 0;
        GUID id = kEnergyMeter;
        if (CM_Get_Device_Interface_List_SizeW(&length, &id, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
            length <= 1)
            return true;
        std::vector<wchar_t> paths(length);
        if (CM_Get_Device_Interface_ListW(&id, nullptr, paths.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) !=
            CR_SUCCESS)
            return true;
        for (const wchar_t *path = paths.data(); *path; path += wcslen(path) + 1) OpenDevice(path);
        if (cores_.empty()) return true;

        fresh_.assign(cores_.size(), NAN);
        latest_ = shown_ = fresh_;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ready_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (stop_ && wake_ && ready_)
            thread_ = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, &Run, this, 0, nullptr));
        return thread_ != nullptr;
    }

    // Returns false when an opened meter no longer answers.
    bool Read() {
        if (!thread_) return cores_.empty();
        ResetEvent(ready_);
        SetEvent(wake_);
        WaitForSingleObject(ready_, kPatience);

        AcquireSRWLockShared(&lock_);
        // While a request hangs the last figures stay, but not for long.
        if (Seconds() - published_ < kStale)
            shown_ = latest_;
        else
            std::fill(shown_.begin(), shown_.end(), NAN);
        const bool good = !failed_;
        ReleaseSRWLockShared(&lock_);
        return good;
    }

    bool HasPackage() const { return Has(-1); }
    bool Has(int core) const { return std::find(cores_.begin(), cores_.end(), core) != cores_.end(); }
    double Watts(int core) const {  // core -1 is the whole package
        const auto found = std::find(cores_.begin(), cores_.end(), core);
        return found == cores_.end() ? NAN : shown_[static_cast<size_t>(found - cores_.begin())];
    }

private:
    static constexpr DWORD kPatience = 100;  // ms
    static constexpr double kStale = 5;      // s

    struct Channel {
        size_t slot = 0;   // position in the device's measurement
        size_t value = 0;  // position in the lists of figures
        ULONGLONG energy = 0, time = 0;
    };
    struct Device {
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::vector<EMI_CHANNEL_MEASUREMENT_DATA> data;
        std::vector<Channel> channels;
    };

    static bool Query(HANDLE handle, DWORD code, void *out, DWORD size) {
        DWORD got = 0;
        return DeviceIoControl(handle, code, nullptr, 0, out, size, &got, nullptr) && got > 0;
    }

    static bool CoreOfChannel(const std::wstring &name, int &core) {
        if (name == L"RAPL_Package0_PKG") {
            core = -1;
            return true;
        }
        int end = 0;
        return swscanf_s(name.c_str(), L"RAPL_Package0_Core%d_CORE%n", &core, &end) == 1 &&
               end == static_cast<int>(name.size()) && core >= 0;
    }

    static std::wstring Text(const BYTE *from, size_t bytes) {
        std::wstring text(bytes / sizeof(wchar_t), L'\0');
        if (!text.empty()) memcpy(&text[0], from, text.size() * sizeof(wchar_t));
        text.resize(wcslen(text.c_str()));
        return text;
    }

    void OpenDevice(const wchar_t *path) {
        HANDLE handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return;
        Device device;
        device.handle = handle;

        EMI_VERSION version = {};
        EMI_METADATA_SIZE size = {};
        std::vector<BYTE> meta;
        if (Query(handle, IOCTL_EMI_GET_VERSION, &version, sizeof(version)) &&
            Query(handle, IOCTL_EMI_GET_METADATA_SIZE, &size, sizeof(size)) && size.MetadataSize > 0 &&
            size.MetadataSize < 65536) {
            meta.resize(size.MetadataSize);
            if (!Query(handle, IOCTL_EMI_GET_METADATA, meta.data(), size.MetadataSize)) meta.clear();
        }

        std::vector<std::wstring> names;
        if (version.EmiVersion == EMI_VERSION_V2 && meta.size() > offsetof(EMI_METADATA_V2, Channels)) {
            USHORT count = 0;
            memcpy(&count, meta.data() + offsetof(EMI_METADATA_V2, ChannelCount), sizeof(count));
            size_t at = offsetof(EMI_METADATA_V2, Channels);
            const size_t header = offsetof(EMI_CHANNEL_V2, ChannelName);
            for (USHORT i = 0; i < count && at + header <= meta.size(); ++i) {
                USHORT bytes = 0;
                memcpy(&bytes, meta.data() + at + offsetof(EMI_CHANNEL_V2, ChannelNameSize), sizeof(bytes));
                if (at + header + bytes > meta.size()) break;
                names.push_back(Text(meta.data() + at + header, bytes));
                at += header + bytes;
            }
        } else if (version.EmiVersion == EMI_VERSION_V1 && meta.size() > offsetof(EMI_METADATA_V1, MeteredHardwareName)) {
            const size_t at = offsetof(EMI_METADATA_V1, MeteredHardwareName);
            names.push_back(Text(meta.data() + at, meta.size() - at));
        }

        for (size_t slot = 0; slot < names.size(); ++slot) {
            int core = 0;
            if (!CoreOfChannel(names[slot], core)) continue;
            device.channels.push_back(Channel{slot, cores_.size()});
            cores_.push_back(core);
        }
        if (device.channels.empty()) {
            CloseHandle(handle);
            return;
        }
        device.data.resize(names.size());
        devices_.push_back(std::move(device));
    }

    // Worker thread only.
    void SampleAll() {
        sampled_ = Seconds();
        bool good = true;
        for (Device &device : devices_) good = Sample(device) && good;
        AcquireSRWLockExclusive(&lock_);
        std::copy(fresh_.begin(), fresh_.end(), latest_.begin());
        published_ = sampled_;
        failed_ = !good;
        ReleaseSRWLockExclusive(&lock_);
    }

    bool Sample(Device &device) {
        const DWORD size = static_cast<DWORD>(device.data.size() * sizeof(EMI_CHANNEL_MEASUREMENT_DATA));
        DWORD got = 0;
        const bool good = DeviceIoControl(device.handle, IOCTL_EMI_GET_MEASUREMENT, nullptr, 0, device.data.data(), size,
                                          &got, nullptr) && got >= size;
        for (Channel &channel : device.channels) {
            double &watts = fresh_[channel.value];
            watts = NAN;
            if (!good) {
                channel.time = 0;
                continue;
            }
            const EMI_CHANNEL_MEASUREMENT_DATA &now = device.data[channel.slot];
            // Energy is in picowatt-hours and time in 100 ns steps, so 1 pWh per step is 0.036 W.
            if (channel.time && now.AbsoluteTime > channel.time && now.AbsoluteEnergy >= channel.energy)
                watts = 0.036 * static_cast<double>(now.AbsoluteEnergy - channel.energy) /
                        static_cast<double>(now.AbsoluteTime - channel.time);
            channel.energy = now.AbsoluteEnergy;
            channel.time = now.AbsoluteTime;
        }
        return good;
    }

    static unsigned __stdcall Run(void *self) {
        auto &meter = *static_cast<EnergyMeter *>(self);
        meter.SampleAll();  // the baseline
        const HANDLE events[] = {meter.stop_, meter.wake_};
        while (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
            if (Seconds() - meter.sampled_ >= kMinSeconds) meter.SampleAll();
            SetEvent(meter.ready_);
        }
        return 0;
    }

    std::vector<Device> devices_;
    std::vector<int> cores_;  // which core each figure belongs to; fixed once the thread runs
    std::vector<double> fresh_, latest_, shown_;  // worker's, shared, reader's
    SRWLOCK lock_ = SRWLOCK_INIT;
    HANDLE stop_ = nullptr, wake_ = nullptr, ready_ = nullptr, thread_ = nullptr;
    double sampled_ = 0, published_ = 0;
    bool failed_ = false;
};

// Load and clock of every logical processor, gathered per physical core.
class ProcessorCounters {
public:
    ProcessorCounters() = default;
    ProcessorCounters(const ProcessorCounters &) = delete;
    ProcessorCounters &operator=(const ProcessorCounters &) = delete;
    ~ProcessorCounters() {
        if (query_) PdhCloseQuery(query_);
    }

    struct Core {
        double loadSum = 0;
        int loads = 0;
        double mhz = NAN;
    };

    // Returns false when the counter library itself does not work.
    bool Open() {
        MapCores();
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
            query_ = nullptr;
            return false;
        }
        if (PdhAddEnglishCounterW(query_, L"\\Processor Information(*)\\% Processor Time", 0, &load_.handle) != ERROR_SUCCESS)
            load_.handle = nullptr;
        if (PdhAddEnglishCounterW(query_, L"\\Processor Information(*)\\Actual Frequency", 0, &clock_.handle) !=
            ERROR_SUCCESS)
            clock_.handle = nullptr;
        if (!load_.handle && !clock_.handle) return true;
        sampled_ = Seconds();
        if (PdhCollectQueryData(query_) != ERROR_SUCCESS) return false;
        // The baseline: with nothing before it, no instance has a figure yet.
        if (load_.handle) ForEach(load_, [](int, bool, double) {});
        if (clock_.handle) ForEach(clock_, [](int, bool, double) {});
        return true;
    }

    bool HasLoad() const { return load_.handle != nullptr; }
    bool HasClock() const { return clock_.handle != nullptr; }
    size_t CoreCount() const { return cores_.size(); }
    const Core &At(size_t core) const { return cores_[core]; }
    double TotalLoad() const { return totalLoad_; }
    double TopClock() const { return topClock_; }

    // Returns false when the counters cannot be read. Leaves the last figures when called again too soon.
    bool Read() {
        if (!load_.handle && !clock_.handle) return true;
        const double now = Seconds();
        if (now - sampled_ < kMinSeconds) return true;
        sampled_ = now;

        totalLoad_ = topClock_ = NAN;
        for (Core &core : cores_) core = Core{};
        if (PdhCollectQueryData(query_) != ERROR_SUCCESS) return false;

        bool good = true;
        if (load_.handle) {
            good = ForEach(load_, [this](int core, bool total, double value) {
                if (total) totalLoad_ = value;
                if (core >= 0) {
                    cores_[core].loadSum += value;
                    ++cores_[core].loads;
                }
            });
        }
        if (clock_.handle) {
            good = ForEach(clock_, [this](int core, bool total, double value) {
                if (total || value <= 0) return;
                topClock_ = std::fmax(topClock_, value);
                if (core >= 0) cores_[core].mhz = std::fmax(cores_[core].mhz, value);
            }) && good;
        }
        return good;
    }

private:
    void MapCores() {
        DWORD size = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &size);
        if (!size) return;
        std::vector<BYTE> data(size);
        if (!GetLogicalProcessorInformationEx(
                RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(data.data()), &size))
            return;
        for (DWORD at = 0; at < size;) {
            const auto *info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(data.data() + at);
            const int core = static_cast<int>(cores_.size());
            const GROUP_AFFINITY &affinity = info->Processor.GroupMask[0];
            for (unsigned bit = 0; bit < 64; ++bit) {
                if (!(affinity.Mask & (static_cast<KAFFINITY>(1) << bit))) continue;
                const size_t index = affinity.Group * 64u + bit;
                if (index >= coreOf_.size()) coreOf_.resize(index + 1, -1);
                coreOf_[index] = core;
            }
            cores_.push_back(Core{});
            at += info->Size;
        }
    }

    // The last two raw samples of a wildcard counter.
    struct Counter {
        PDH_HCOUNTER handle = nullptr;
        std::vector<BYTE> now, before;
        DWORD instances = 0;  // in "before"
    };

    static PDH_RAW_COUNTER_ITEM_W *Items(std::vector<BYTE> &buffer) {
        return reinterpret_cast<PDH_RAW_COUNTER_ITEM_W *>(buffer.data());
    }

    // Instances are named "group,number", plus "group,_Total" and "_Total". Each one is worked out by itself:
    // PDH's formatted array fails as a whole when a single processor's counter steps back.
    template <class Use>
    bool ForEach(Counter &counter, Use use) {
        DWORD size = static_cast<DWORD>(counter.now.size()), count = 0;
        PDH_STATUS status = PdhGetRawCounterArrayW(counter.handle, &size, &count, size ? Items(counter.now) : nullptr);
        if (status == static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
            counter.now.resize(size);
            status = PdhGetRawCounterArrayW(counter.handle, &size, &count, Items(counter.now));
        }
        if (status != ERROR_SUCCESS) {
            counter.instances = 0;
            return false;
        }
        for (DWORD i = 0; i < count && i < counter.instances; ++i) {
            PDH_RAW_COUNTER_ITEM_W &item = Items(counter.now)[i], &old = Items(counter.before)[i];
            PDH_FMT_COUNTERVALUE value = {};
            if (wcscmp(item.szName, old.szName) != 0 ||
                PdhCalculateCounterFromRawValue(counter.handle, PDH_FMT_DOUBLE, &item.RawValue, &old.RawValue, &value) !=
                    ERROR_SUCCESS ||
                (value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA))
                continue;
            unsigned group = 0, number = 0;
            int end = 0, core = -1;
            if (swscanf_s(item.szName, L"%u,%u%n", &group, &number, &end) == 2 && !item.szName[end]) {
                const size_t index = group * 64u + number;
                if (index < coreOf_.size()) core = coreOf_[index];
                use(core, false, value.doubleValue);
            } else if (wcscmp(item.szName, L"_Total") == 0) {
                use(-1, true, value.doubleValue);
            }
        }
        counter.now.swap(counter.before);
        counter.instances = count;
        return true;
    }

    PDH_HQUERY query_ = nullptr;
    Counter load_, clock_;
    std::vector<int> coreOf_;  // index: group * 64 + number
    std::vector<Core> cores_;
    double totalLoad_ = NAN, topClock_ = NAN;
    double sampled_ = 0;
};

// Traffic of the physical adapters that are up, summed.
class NetworkTraffic {
public:
    // Returns false when this machine has no physical adapter or the list cannot be read.
    bool Open() {
        if (!Scan() || physical_.empty()) return false;
        sampled_ = Seconds();
        Collect(last_);
        return true;
    }

    // Returns false when the list cannot be read. Speeds are in bytes a second.
    bool Read(double &down, double &up) {
        const double now = Seconds();
        const double elapsed = now - sampled_;
        if (elapsed < kMinSeconds) return true;
        if (now - scanned_ >= kRescan && !Scan()) {
            down = up = NAN;
            last_.clear();
            sampled_ = now;
            return false;
        }
        Collect(current_);
        double in = 0, out = 0;
        for (const Sample &sample : current_) {
            for (const Sample &before : last_) {
                if (before.luid != sample.luid) continue;
                // The counters start again when a driver is reset.
                if (sample.in >= before.in) in += static_cast<double>(sample.in - before.in);
                if (sample.out >= before.out) out += static_cast<double>(sample.out - before.out);
            }
        }
        down = in / elapsed;
        up = out / elapsed;
        last_.swap(current_);
        sampled_ = now;
        return true;
    }

private:
    static constexpr double kRescan = 30;  // s, for adapters plugged in or removed

    struct Sample {
        ULONG64 luid, in, out;
    };

    // The whole interface table costs ten times more than asking about the few real adapters in it.
    bool Scan() {
        MIB_IF_TABLE2 *table = nullptr;
        if (GetIfTable2Ex(MibIfTableRaw, &table) != NO_ERROR) return false;
        physical_.clear();
        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const MIB_IF_ROW2 &row = table->Table[i];
            if (row.InterfaceAndOperStatusFlags.HardwareInterface && !row.InterfaceAndOperStatusFlags.FilterInterface &&
                row.Type != IF_TYPE_SOFTWARE_LOOPBACK)
                physical_.push_back(row.InterfaceLuid);
        }
        FreeMibTable(table);
        scanned_ = Seconds();
        return true;
    }

    void Collect(std::vector<Sample> &samples) const {
        samples.clear();
        for (const NET_LUID &luid : physical_) {
            MIB_IF_ROW2 row = {};
            row.InterfaceLuid = luid;
            if (GetIfEntry2(&row) == NO_ERROR && row.OperStatus == IfOperStatusUp)
                samples.push_back(Sample{luid.Value, row.InOctets, row.OutOctets});
        }
    }

    std::vector<NET_LUID> physical_;
    std::vector<Sample> last_, current_;
    double sampled_ = 0, scanned_ = 0;
};

class SystemProvider : public Provider {
public:
    void Open(std::vector<Sensor> &list) override {
        try {
            OpenProcessor(list);
            OpenMemory(list);
            OpenNetwork(list);
        } catch (...) {
        }
    }

    void Read(std::vector<Sensor> &list) override {
        try {
            ReadProcessor(list);
            ReadMemory(list);
            ReadNetwork(list);
        } catch (...) {
        }
    }

    std::wstring Problem() const override {
        try {
            if (countersFailed_) return L"Nu pot citi sarcina și frecvența procesorului.";
            if (powerFailed_) return L"Nu pot citi consumul procesorului.";
            if (memoryFailed_) return L"Nu pot citi memoria folosită.";
            if (networkFailed_) return L"Nu pot citi traficul de rețea.";
        } catch (...) {
        }
        return std::wstring();
    }

private:
    struct CoreRows {
        int power = -1, load = -1, clock = -1;
    };

    void OpenProcessor(std::vector<Sensor> &list) {
        countersFailed_ = !counters_.Open();
        powerFailed_ = !meter_.Open();
        const std::wstring name = ProcessorName();
        auto add = [&](const std::wstring &label, Unit unit, Rank rank, bool detail) {
            return Add(list, Group::Cpu, name, label, unit, rank, detail);
        };

        if (meter_.HasPackage()) power_ = add(L"Consum", Unit::Watt, Rank::Power, false);
        if (counters_.HasLoad()) load_ = add(L"Sarcină", Unit::Percent, Rank::Load, false);
        if (counters_.HasClock()) clock_ = add(L"Frecvență", Unit::Megahertz, Rank::Clock, false);

        rows_.resize(counters_.CoreCount());
        for (size_t i = 0; i < rows_.size(); ++i)
            if (meter_.Has(static_cast<int>(i)))
                rows_[i].power = add(L"Consum nucleu " + std::to_wstring(i + 1), Unit::Watt, Rank::Power, true);
        if (counters_.HasLoad())
            for (size_t i = 0; i < rows_.size(); ++i)
                rows_[i].load = add(L"Sarcină nucleu " + std::to_wstring(i + 1), Unit::Percent, Rank::Load, true);
        if (counters_.HasClock())
            for (size_t i = 0; i < rows_.size(); ++i)
                rows_[i].clock = add(L"Frecvență nucleu " + std::to_wstring(i + 1), Unit::Megahertz, Rank::Clock, true);
    }

    void ReadProcessor(std::vector<Sensor> &list) {
        powerFailed_ = !meter_.Read();
        countersFailed_ = !counters_.Read();
        Set(list, power_, meter_.Watts(-1));
        Set(list, load_, counters_.TotalLoad());
        Set(list, clock_, counters_.TopClock());
        for (size_t i = 0; i < rows_.size(); ++i) {
            const ProcessorCounters::Core &core = counters_.At(i);
            Set(list, rows_[i].power, meter_.Watts(static_cast<int>(i)));
            Set(list, rows_[i].load, core.loads ? core.loadSum / core.loads : NAN);
            Set(list, rows_[i].clock, core.mhz);
        }
    }

    void OpenMemory(std::vector<Sensor> &list) {
        MEMORYSTATUSEX status = {sizeof(status)};
        if (!GlobalMemoryStatusEx(&status) || !status.ullTotalPhys) return;
        memoryLoad_ = Add(list, Group::Memory, L"Memorie", L"Utilizare", Unit::Percent, Rank::Load);
        memoryUsed_ = Add(list, Group::Memory, L"Memorie", L"Folosită", Unit::Gigabyte, Rank::Capacity);
    }

    void ReadMemory(std::vector<Sensor> &list) {
        if (memoryLoad_ < 0) return;
        MEMORYSTATUSEX status = {sizeof(status)};
        double used = NAN, load = NAN;
        memoryFailed_ = !GlobalMemoryStatusEx(&status) || !status.ullTotalPhys;
        if (!memoryFailed_) {
            const double bytes = static_cast<double>(status.ullTotalPhys - status.ullAvailPhys);
            used = bytes / (1024.0 * 1024.0 * 1024.0);
            load = 100.0 * bytes / static_cast<double>(status.ullTotalPhys);
        }
        Set(list, memoryLoad_, load);
        Set(list, memoryUsed_, used);
    }

    void OpenNetwork(std::vector<Sensor> &list) {
        if (!network_.Open()) return;
        down_ = Add(list, Group::Network, L"Rețea", L"Descărcare", Unit::MegabytePerSecond, Rank::Speed);
        up_ = Add(list, Group::Network, L"Rețea", L"Încărcare", Unit::MegabytePerSecond, Rank::Speed);
    }

    void ReadNetwork(std::vector<Sensor> &list) {
        if (down_ < 0) return;
        networkFailed_ = !network_.Read(downBytes_, upBytes_);
        Set(list, down_, downBytes_ / 1e6);
        Set(list, up_, upBytes_ / 1e6);
    }

    EnergyMeter meter_;
    ProcessorCounters counters_;
    NetworkTraffic network_;
    std::vector<CoreRows> rows_;
    int power_ = -1, load_ = -1, clock_ = -1;
    int memoryLoad_ = -1, memoryUsed_ = -1;
    int down_ = -1, up_ = -1;
    double downBytes_ = NAN, upBytes_ = NAN;
    bool countersFailed_ = false, powerFailed_ = false, memoryFailed_ = false, networkFailed_ = false;
};

}  // namespace

std::unique_ptr<Provider> MakeSystemProvider() { return std::make_unique<SystemProvider>(); }
