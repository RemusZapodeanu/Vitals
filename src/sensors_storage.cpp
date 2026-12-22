// Physical drives. Every handle is opened with access 0, which needs no admin and cannot write to a drive.
#include "sensors.h"

#include <winioctl.h>

#include <cstddef>
#include <cstring>

namespace {

constexpr ULONGLONG kHealthInterval = 30000;  // ms
constexpr double kMinSeconds = 0.2;           // a rate over less than this is mostly timer noise

double Seconds() {
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(frequency.QuadPart);
}

void Set(std::vector<Sensor> &list, int index, double value) {
    if (index >= 0 && static_cast<size_t>(index) < list.size()) list[index].value = value;
}

HANDLE OpenDrive(DWORD number) {
    const std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(number);
    return CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}

bool Query(HANDLE drive, DWORD code, void *in, DWORD inSize, void *out, DWORD outSize, DWORD *got = nullptr) {
    DWORD returned = 0;
    const bool good = DeviceIoControl(drive, code, in, inSize, out, outSize, &returned, nullptr) != 0;
    if (got) *got = returned;
    return good;
}

struct Identity {
    std::wstring model;
    STORAGE_BUS_TYPE bus = BusTypeUnknown;
    bool removable = false;
};

std::wstring Trimmed(const BYTE *data, DWORD size, DWORD offset) {
    std::wstring text;
    if (!offset) return text;
    for (DWORD i = offset; i < size && data[i]; ++i) text += static_cast<wchar_t>(data[i]);
    while (!text.empty() && text.back() == L' ') text.pop_back();
    text.erase(0, text.find_first_not_of(L' '));
    return text;
}

bool Identify(HANDLE drive, Identity &identity) {
    STORAGE_PROPERTY_QUERY query = {StorageDeviceProperty, PropertyStandardQuery, {0}};
    alignas(8) BYTE out[1024] = {};
    DWORD got = 0;
    if (!Query(drive, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), out, sizeof(out), &got) ||
        got < sizeof(STORAGE_DEVICE_DESCRIPTOR))
        return false;
    const auto *descriptor = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(out);
    identity.bus = descriptor->BusType;
    identity.removable = descriptor->RemovableMedia != 0;
    const std::wstring vendor = Trimmed(out, got, descriptor->VendorIdOffset);
    identity.model = Trimmed(out, got, descriptor->ProductIdOffset);
    // "ATA" and "NVMe" name the protocol, not the maker.
    if (!vendor.empty() && vendor != L"ATA" && vendor != L"NVMe") identity.model = vendor + L" " + identity.model;
    return true;
}

// Unknown counts as spinning: the drive is then only queried while it is powered.
bool HasPlatters(HANDLE drive) {
    STORAGE_PROPERTY_QUERY query = {StorageDeviceSeekPenaltyProperty, PropertyStandardQuery, {0}};
    DEVICE_SEEK_PENALTY_DESCRIPTOR out = {};
    DWORD got = 0;
    if (!Query(drive, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &out, sizeof(out), &got) || got < sizeof(out))
        return true;
    return out.IncursSeekPenalty != 0;
}

bool PoweredOn(HANDLE drive) {
    BOOL on = TRUE;
    return !GetDevicePowerState(drive, &on) || on;
}

struct Health {
    double temperature = NAN, life = NAN, written = NAN, hours = NAN;
};

double LittleEndian(const BYTE *data, int bytes) {
    double value = 0;
    for (int i = bytes - 1; i >= 0; --i) value = value * 256 + data[i];
    return value;
}

// NVMe log page 2, SMART / Health Information.
bool NvmeHealth(HANDLE drive, Health &health) {
    constexpr DWORD kLog = 512;
    constexpr size_t kHeader = offsetof(STORAGE_PROPERTY_QUERY, AdditionalParameters);
    alignas(8) BYTE buffer[kHeader + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) + kLog] = {};
    auto *query = reinterpret_cast<STORAGE_PROPERTY_QUERY *>(buffer);
    query->PropertyId = StorageDeviceProtocolSpecificProperty;
    query->QueryType = PropertyStandardQuery;
    auto *request = reinterpret_cast<STORAGE_PROTOCOL_SPECIFIC_DATA *>(buffer + kHeader);
    request->ProtocolType = ProtocolTypeNvme;
    request->DataType = NVMeDataTypeLogPage;
    request->ProtocolDataRequestValue = 2;
    request->ProtocolDataOffset = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    request->ProtocolDataLength = kLog;

    DWORD got = 0;
    if (!Query(drive, IOCTL_STORAGE_QUERY_PROPERTY, buffer, sizeof(buffer), buffer, sizeof(buffer), &got)) return false;
    const auto *reply = reinterpret_cast<const STORAGE_PROTOCOL_DATA_DESCRIPTOR *>(buffer);
    const size_t start = offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData);
    const DWORD offset = reply->ProtocolSpecificData.ProtocolDataOffset;
    if (reply->ProtocolSpecificData.ProtocolDataLength < kLog || offset > sizeof(buffer) ||
        start + offset + kLog > sizeof(buffer) || got < start + offset + kLog)
        return false;
    const BYTE *log = buffer + start + offset;

    const int kelvin = log[1] | (log[2] << 8);
    if (kelvin) health.temperature = kelvin - 273;
    health.life = log[5] < 100 ? 100 - log[5] : 0;  // byte 5 is "percentage used", which may pass 100
    // One data unit is 1000 blocks of 512 bytes.
    health.written = LittleEndian(log + 48, 16) * 512000.0 / (1024.0 * 1024.0 * 1024.0 * 1024.0);
    health.hours = LittleEndian(log + 128, 16);
    // A drive that answers with filler bytes gives numbers too long to print.
    if (health.written > 1e9) health.written = NAN;
    if (health.hours > 1e8) health.hours = NAN;
    return true;
}

// The ATA SMART table, which the storage stack returns along with its failure prediction.
bool AtaHealth(HANDLE drive, bool platters, Health &health) {
    STORAGE_PREDICT_FAILURE out = {};
    DWORD got = 0;
    if (!Query(drive, IOCTL_STORAGE_PREDICT_FAILURE, nullptr, 0, &out, sizeof(out), &got) || got < sizeof(out))
        return false;

    bool found = false;
    double airflow = NAN;
    for (int i = 0; i < 30; ++i) {
        // 12 bytes each, after a 2 byte revision: id, flags(2), current, worst, raw(6), reserved.
        const BYTE *attribute = out.VendorSpecific + 2 + i * 12;
        const BYTE id = attribute[0], current = attribute[3], raw = attribute[5];
        if (!id) continue;
        found = true;
        if (id == 194 && raw > 0 && raw < 128) health.temperature = raw;
        if (id == 190 && raw > 0 && raw < 128) airflow = raw;
        // Some makers keep fractions of an hour above the low four bytes.
        if (id == 9) health.hours = LittleEndian(attribute + 5, 4);
        // "SSD life left" on the Kingston drive; other makers use other numbers, which are not guessed here.
        if (id == 231 && !platters && current <= 100) health.life = current;
    }
    if (std::isnan(health.temperature)) health.temperature = airflow;
    return found;
}

struct Drive {
    DWORD number = 0;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::wstring model;  // as the drive reports it, possibly empty
    STORAGE_BUS_TYPE bus = BusTypeUnknown;
    bool platters = false;
    int temperature = -1, life = -1, written = -1, hours = -1, readSpeed = -1, writeSpeed = -1;
    std::wstring device;  // heading; differs from the model only between twins
    Health health;
    bool failed = false;
    ULONGLONG nextPoll = 0;
    LONGLONG bytesRead = 0, bytesWritten = 0;
    double sampled = 0;  // 0: no earlier counters
    double reading = NAN, writing = NAN;

    bool Nvme() const { return bus == BusTypeNvme; }
    bool Ata() const { return bus == BusTypeAta || bus == BusTypeSata || bus == BusTypeRAID; }
    // An open handle would stop Windows from ejecting these, so they are not held between reads.
    bool External() const { return bus == BusTypeUsb || bus == BusType1394; }
    bool HasHealth() const { return temperature >= 0 || life >= 0 || written >= 0 || hours >= 0; }

    void Close() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }

    bool ReadHealth(Health &result) const {
        return Nvme() ? NvmeHealth(handle, result) : AtaHealth(handle, platters, result);
    }

    // The counters are kept by the disk stack itself, so asking does not touch the medium.
    void ReadSpeed() {
        DISK_PERFORMANCE now = {};
        if (handle == INVALID_HANDLE_VALUE || !Query(handle, IOCTL_DISK_PERFORMANCE, nullptr, 0, &now, sizeof(now))) {
            reading = writing = NAN;
            sampled = 0;
            return;
        }
        const double time = Seconds();
        const double elapsed = time - sampled;
        if (sampled > 0 && elapsed < kMinSeconds) return;
        reading = writing = NAN;
        if (sampled > 0) {
            const LONGLONG in = now.BytesRead.QuadPart - bytesRead, out = now.BytesWritten.QuadPart - bytesWritten;
            if (in >= 0) reading = static_cast<double>(in) / elapsed / 1e6;
            if (out >= 0) writing = static_cast<double>(out) / elapsed / 1e6;
        }
        bytesRead = now.BytesRead.QuadPart;
        bytesWritten = now.BytesWritten.QuadPart;
        sampled = time;
    }
};

class StorageProvider : public Provider {
public:
    StorageProvider() = default;
    StorageProvider(const StorageProvider &) = delete;
    StorageProvider &operator=(const StorageProvider &) = delete;
    ~StorageProvider() override {
        for (Drive &drive : drives_) drive.Close();
    }

    void Open(std::vector<Sensor> &list) override {
        try {
            for (DWORD number = 0; number < 32; ++number) OpenOne(list, number);
        } catch (...) {
        }
    }

    void Read(std::vector<Sensor> &list) override {
        try {
            for (Drive &drive : drives_) ReadOne(list, drive);
        } catch (...) {
        }
    }

    std::wstring Problem() const override {
        try {
            for (const Drive &drive : drives_)
                if (drive.failed) return L"Nu pot citi starea discului " + drive.device + L".";
        } catch (...) {
        }
        return std::wstring();
    }

private:
    void OpenOne(std::vector<Sensor> &list, DWORD number) {
        Drive drive;
        drive.number = number;
        drive.handle = OpenDrive(number);
        if (drive.handle == INVALID_HANDLE_VALUE) return;

        Identity identity;
        // Card readers, sticks and virtual disks have neither a temperature nor wear to show.
        if (!Identify(drive.handle, identity) || identity.removable || identity.bus == BusTypeVirtual ||
            identity.bus == BusTypeFileBackedVirtual || identity.bus == BusTypeSpaces) {
            drive.Close();
            return;
        }
        drive.bus = identity.bus;
        drive.model = identity.model;
        const std::wstring title = identity.model.empty() ? L"Disc " + std::to_wstring(number) : identity.model;
        int twins = 1;
        for (const Drive &other : drives_)
            if (other.model == drive.model) ++twins;
        drive.device = twins > 1 ? title + L" (" + std::to_wstring(twins) + L")" : title;

        auto add = [&](const wchar_t *name, Unit unit, Rank rank, bool detail) {
            list.push_back(Sensor{Group::Disk, drive.device, name, unit, rank, detail});
            return static_cast<int>(list.size()) - 1;
        };

        if (drive.Nvme() || drive.Ata()) {
            drive.platters = !drive.Nvme() && HasPlatters(drive.handle);
            // A sleeping disk is left asleep: it gets the two readings every hard disk has.
            const bool asleep = drive.platters && !PoweredOn(drive.handle);
            if (!asleep) {
                const bool good = drive.ReadHealth(drive.health);
                if (!good) drive.health = Health{};
                // A RAID volume has no health of its own to miss.
                drive.failed = !good && drive.bus != BusTypeRAID;
                drive.nextPoll = GetTickCount64() + kHealthInterval;
            }
            const Health &health = drive.health;
            if (asleep || !std::isnan(health.temperature))
                drive.temperature = add(L"Temperatură", Unit::Celsius, Rank::Temperature, false);
            if (!std::isnan(health.life))
                drive.life = add(L"Viață rămasă", Unit::Percent, Rank::Health, true);
            if (!std::isnan(health.written))
                drive.written = add(L"Date scrise", Unit::Terabyte, Rank::Health, true);
            if (asleep || !std::isnan(health.hours))
                drive.hours = add(L"Ore de funcționare", Unit::Hours, Rank::Health, true);
        }

        drive.ReadSpeed();
        if (drive.sampled > 0) {
            drive.readSpeed = add(L"Citire", Unit::MegabytePerSecond, Rank::Speed, true);
            drive.writeSpeed = add(L"Scriere", Unit::MegabytePerSecond, Rank::Speed, true);
        }
        Publish(list, drive);
        if (drive.External()) drive.Close();
        drives_.push_back(std::move(drive));
    }

    void ReadOne(std::vector<Sensor> &list, Drive &drive) {
        if (drive.External()) {
            drive.handle = OpenDrive(drive.number);
            // The number may have passed to another drive since the last read.
            Identity identity;
            if (drive.handle != INVALID_HANDLE_VALUE && (!Identify(drive.handle, identity) || identity.model != drive.model))
                drive.Close();
        }

        drive.ReadSpeed();

        if (drive.HasHealth()) {
            if (drive.platters && !PoweredOn(drive.handle)) {
                drive.health = Health{};
                drive.failed = false;
                drive.nextPoll = 0;  // read as soon as something else wakes it
            } else if (GetTickCount64() >= drive.nextPoll) {
                Health health;
                drive.failed = !drive.ReadHealth(health);
                drive.health = drive.failed ? Health{} : health;
                drive.nextPoll = GetTickCount64() + kHealthInterval;
            }
        }

        Publish(list, drive);
        if (drive.External()) drive.Close();
    }

    static void Publish(std::vector<Sensor> &list, const Drive &drive) {
        Set(list, drive.temperature, drive.health.temperature);
        Set(list, drive.life, drive.health.life);
        Set(list, drive.written, drive.health.written);
        Set(list, drive.hours, drive.health.hours);
        Set(list, drive.readSpeed, drive.reading);
        Set(list, drive.writeSpeed, drive.writing);
    }

    std::vector<Drive> drives_;
};

}  // namespace

std::unique_ptr<Provider> MakeStorageProvider() { return std::make_unique<StorageProvider>(); }
