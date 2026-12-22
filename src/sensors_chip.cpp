// PawnIO sensors: processor temperatures, board temperatures, fans and voltages, DIMM temperatures.
// The only code that talks to hardware. All it writes is what a read needs: the SMN address, Super I/O
// configuration enter/exit, device, bank and register selects, the SMBus port switch and SMBus read
// transactions. There is no code path that writes a fan, voltage or limit register, or to a DIMM.
//
// IOCTLs: PawnIO pawnio_um.h. Function names and arguments: PawnIO.Modules 0.2.12. Registers, scaling
// and labels: LibreHardwareMonitor, checked against the Linux k10temp, it87 and spd5118 drivers.
#include "sensors.h"

#include <intrin.h>
#include <sddl.h>

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <initializer_list>

#include "resource.h"

#pragma comment(lib, "advapi32.lib")

namespace {

constexpr DWORD kLoadBinary = 0xA1B22084;  // CTL_CODE(41394, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)
constexpr DWORD kExecute = 0xA1B22104;     // CTL_CODE(41394, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS)

constexpr DWORD kWaitMs = 50;
constexpr DWORD kOpenWaitMs = 1000;  // detection runs once, so it can wait longer
constexpr ULONGLONG kDimmPeriodMs = 5000;

const wchar_t *const kBusy = L"Alt program ține ocupată magistrala: unii senzori lipsesc.";

std::wstring RegistryText(const wchar_t *key, const wchar_t *value, const wchar_t *fallback) {
    wchar_t text[256] = {};
    DWORD bytes = sizeof(text);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, text, &bytes) != ERROR_SUCCESS)
        return fallback;
    std::wstring result = text;
    while (!result.empty() && result.back() == L' ') result.pop_back();
    return result.empty() ? fallback : result;
}

// A PawnIO handle with one signed module in it.
class Module {
public:
    Module() = default;
    Module(const Module &) = delete;
    Module &operator=(const Module &) = delete;
    ~Module() { Close(); }

    // Empty when loaded, otherwise the line to show.
    std::wstring Load(int resource, const wchar_t *name) {
        handle_ = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                              nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                return L"PawnIO lipsește (pawnio.eu): fără temperaturi și ventilatoare.";
            if (error == ERROR_ACCESS_DENIED)
                return L"Acces refuzat la PawnIO: porniți ca administrator.";
            return L"PawnIO nu poate fi deschis (eroarea " + std::to_wstring(error) + L").";
        }
        const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(resource), MAKEINTRESOURCEW(10));  // RT_RCDATA
        const HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
        void *blob = loaded ? LockResource(loaded) : nullptr;
        DWORD returned = 0;
        if (blob && DeviceIoControl(handle_, kLoadBinary, blob, SizeofResource(nullptr, found), nullptr, 0, &returned,
                                    nullptr))
            return {};
        const DWORD error = GetLastError();
        Close();
        return std::wstring(L"Modulul PawnIO ") + name + L" nu s-a încărcat (eroarea " + std::to_wstring(error) + L").";
    }

    // Every function used here takes at most four arguments and returns at most one value.
    bool Call(const char *function, std::initializer_list<uint64_t> arguments, uint64_t *result = nullptr) const {
        struct {
            char function[32];
            uint64_t arguments[4];
        } request = {};
        strcpy_s(request.function, function);
        size_t count = 0;
        for (const uint64_t argument : arguments) request.arguments[count++] = argument;
        const DWORD in = static_cast<DWORD>(sizeof(request.function) + count * sizeof(uint64_t));
        const DWORD out = result ? static_cast<DWORD>(sizeof(uint64_t)) : 0;
        DWORD returned = 0;
        return DeviceIoControl(handle_, kExecute, &request, in, result, out, &returned, nullptr) && returned == out;
    }

private:
    void Close() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }

    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

// One of the mutexes monitoring tools agree on.
class BusMutex {
public:
    explicit BusMutex(const wchar_t *name) {
        // Open to everyone, so that unelevated tools can still take it when this process made it.
        SECURITY_ATTRIBUTES attributes = {sizeof(attributes), nullptr, FALSE};
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)", SDDL_REVISION_1,
                                                                 &attributes.lpSecurityDescriptor, nullptr)) {
            handle_ = CreateMutexW(&attributes, FALSE, name);
            LocalFree(attributes.lpSecurityDescriptor);
        }
        if (!handle_) handle_ = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
    }
    BusMutex(const BusMutex &) = delete;
    BusMutex &operator=(const BusMutex &) = delete;
    ~BusMutex() {
        if (handle_) CloseHandle(handle_);
    }
    HANDLE handle() const { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

// Holds a bus mutex for a scope. False when it stayed busy, and then the hardware is left alone.
class Lock {
public:
    Lock(const BusMutex &mutex, DWORD waitMs) : handle_(mutex.handle()) {
        const DWORD result = handle_ ? WaitForSingleObject(handle_, waitMs) : WAIT_FAILED;
        held_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    ~Lock() {
        if (held_) ReleaseMutex(handle_);
    }
    explicit operator bool() const { return held_; }

private:
    HANDLE handle_;
    bool held_ = false;
};

// ---- Processor: temperatures over the System Management Network

constexpr uint32_t kTctl = 0x00059800;
constexpr uint32_t kCcd1 = 0x00059B08;  // then one dword per CCD

double DecodeTctl(uint32_t raw) {
    if (raw == 0 || raw == 0xFFFFFFFF) return NAN;
    double celsius = (raw >> 21) * 0.125;
    if ((raw & 0x80000) || (raw & 0x30000) == 0x30000) celsius -= 49;  // the register is on the shifted range
    return celsius > 0 && celsius < 150 ? celsius : NAN;
}

double DecodeCcd(uint32_t raw) {
    if (raw == 0xFFFFFFFF || !(raw & 0x800)) return NAN;  // bit 11: valid
    const double celsius = (raw & 0x7FF) * 0.125 - 49;
    return celsius > 0 && celsius < 125 ? celsius : NAN;
}

// Some early Ryzen models report Tctl above the real temperature (the table Linux k10temp uses).
double TctlOffset(const std::wstring &processor) {
    struct Model {
        const wchar_t *name;
        double offset;
    };
    const Model models[] = {{L"Ryzen 5 1600X", 20}, {L"Ryzen 7 1700X", 20},      {L"Ryzen 7 1800X", 20},
                            {L"Ryzen 7 2700X", 10}, {L"Ryzen Threadripper 19", 27}, {L"Ryzen Threadripper 29", 27}};
    for (const Model &model : models)
        if (processor.find(model.name) != std::wstring::npos) return model.offset;
    return 0;
}

// The CCD registers move between processor models; these two ranges use kCcd1.
bool HasKnownCcdRegisters() {
    int regs[4] = {};
    __cpuid(regs, 1);
    const int base = (regs[0] >> 8) & 0xF;
    const int family = base == 0xF ? base + ((regs[0] >> 20) & 0xFF) : base;
    const int model = ((regs[0] >> 4) & 0xF) | (((regs[0] >> 16) & 0xF) << 4);
    return (family == 0x19 && model >= 0x60 && model <= 0x7F) || (family == 0x1A && model >= 0x40 && model <= 0x4F);
}

class Processor {
public:
    std::wstring Open(std::vector<Sensor> &list) {
        const std::wstring why = module_.Load(IDR_AMDFAMILY17, L"AMDFamily17");
        if (!why.empty()) return why;
        const std::wstring device = RegistryText(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                                                 L"ProcessorNameString", L"Procesor");
        offset_ = TctlOffset(device);
        Lock lock(pci_, kOpenWaitMs);
        if (!lock) return kBusy;
        Add(list, device, kTctl, L"Temperatură (Tctl/Tdie)");
        if (HasKnownCcdRegisters())
            for (uint32_t ccd = 0; ccd < 8; ccd++)
                Add(list, device, kCcd1 + 4 * ccd, L"Temperatură CCD" + std::to_wstring(ccd + 1));
        return channels_.empty() ? L"Temperatura procesorului nu poate fi citită." : L"";
    }

    void Read(std::vector<Sensor> &list) {
        if (channels_.empty()) return;
        Lock lock(pci_, kWaitMs);
        for (const Channel &channel : channels_) list[channel.index].value = lock ? Celsius(channel.address) : NAN;
    }

private:
    struct Channel {
        uint32_t address;
        size_t index;
    };

    double Celsius(uint32_t address) const {
        uint64_t raw = 0;
        if (!module_.Call("ioctl_read_smn", {address}, &raw)) return NAN;
        return address == kTctl ? DecodeTctl(static_cast<uint32_t>(raw)) - offset_ : DecodeCcd(static_cast<uint32_t>(raw));
    }

    void Add(std::vector<Sensor> &list, const std::wstring &device, uint32_t address, const std::wstring &name) {
        const double value = Celsius(address);
        if (std::isnan(value)) return;
        channels_.push_back({address, list.size()});
        list.push_back({Group::Cpu, device, name, Unit::Celsius, Rank::Temperature, false, value});
    }

    Module module_;
    BusMutex pci_{L"Global\\Access_PCI"};
    std::vector<Channel> channels_;
    double offset_ = 0;
};

// ---- Board: the ITE IT8689E environment controller behind the LPC bus

constexpr uint64_t kIt8689 = 0x8689;
constexpr uint8_t kRegConfiguration = 0x00, kRegBank = 0x06, kRegFan16Bit = 0x0C, kRegVendor = 0x58;
constexpr uint8_t kRegTemperature = 0x29;  // six in a row
constexpr uint8_t kRegFanLow[] = {0x0D, 0x0E, 0x0F, 0x80, 0x82, 0x4C};
constexpr uint8_t kRegFanHigh[] = {0x18, 0x19, 0x1A, 0x81, 0x83, 0x4D};

const wchar_t *const kTemperatureNames[] = {
    L"Temperatură sistem",         L"Temperatură chipset", L"Temperatură procesor (placă)",
    L"Temperatură slot PCIe x16",  L"Temperatură VRM",     L"Temperatură VRM SoC",
};
// The sources disagree on which of fans 5 and 6 is CPU_OPT and which is the pump header.
const wchar_t *const kFanNames[] = {
    L"Ventilator procesor",  L"Ventilator sistem 1", L"Ventilator sistem 2",
    L"Ventilator sistem 3",  L"Ventilator 5",        L"Ventilator 6",
};

struct Rail {
    uint8_t reg;
    double chip;         // divider inside the chip
    double board;        // resistor divider on the board
    const wchar_t *name; // null where the label cannot be confirmed
    bool detail;
};
// The CMOS battery (0x28) is left out: the chip measures it again only when told to, which is a write.
const Rail kRails[] = {
    {0x20, 1, 1, L"Tensiune Vcore", false},
    {0x21, 1, 1 + 29.4 / 45.3, L"Tensiune +3,3 V", false},
    {0x22, 1, 1 + 10.0 / 2, L"Tensiune +12 V", false},
    {0x23, 1, 1 + 15.0 / 10, L"Tensiune +5 V", false},
    {0x24, 1, 1, L"Tensiune SoC", false},
    {0x25, 1, 1, L"Tensiune MISC", true},
    {0x26, 1, 1, nullptr, true},  // DDR5 5 V for LibreHardwareMonitor, ignored by it87 on this board
    {0x27, 2, 1, L"Tensiune +3,3 V standby", true},
    {0x2F, 2, 1, L"Tensiune AVCC 3,3 V", true},
};

class Mainboard {
public:
    std::wstring Open(std::vector<Sensor> &list) {
        const std::wstring why = module_.Load(IDR_LPCIO, L"LpcIO");
        if (!why.empty()) return why;
        Lock lock(isa_, kOpenWaitMs);
        if (!lock) return kBusy;

        const uint64_t chip = Detect();
        if (chip != 0 && chip != 0xFFFF && chip != kIt8689) {
            wchar_t line[128] = {};
            swprintf_s(line, L"Cip necunoscut pe placa de bază (0x%04X): fără ventilatoare.",
                       static_cast<unsigned>(chip));
            return line;
        }
        const wchar_t *const unreadable = L"Cipul plăcii de bază nu răspunde: fără ventilatoare și tensiuni.";
        uint8_t vendor = 0, configuration = 0, bank = 0, fan16 = 0;
        if (!indexPort_ || !Register(kRegConfiguration, configuration) || !(configuration & 0x10) || !EnterBank0(bank))
            return unreadable;
        // The vendor register is banked, unlike the configuration one, so it is read in bank 0.
        if (!Register(kRegVendor, vendor) || (vendor != 0x90 && vendor != 0x7F)) {
            LeaveBank0(bank);
            return unreadable;
        }

        const std::wstring device =
            RegistryText(L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardProduct", L"Placa de bază");
        // LibreHardwareMonitor's B650 AORUS ELITE table; it87 gives the same for this very board.
        const bool known = device.rfind(L"B650", 0) == 0 && device.find(L"AORUS ELITE") != std::wstring::npos;

        for (uint8_t i = 0; i < 6; i++)
            Add(list, device, {Unit::Celsius, static_cast<uint8_t>(kRegTemperature + i), 0, 1, 0},
                known ? kTemperatureNames[i] : L"Temperatură " + std::to_wstring(i + 1), false);

        int number = 0;
        for (const Rail &rail : kRails) {
            number++;
            if (known && !rail.name) continue;
            Add(list, device, {Unit::Volt, rail.reg, 0, 0.012 * rail.chip * (known ? rail.board : 1), 0},
                known ? rail.name : L"Tensiune " + std::to_wstring(number), known && rail.detail);
        }

        // Fans 4 to 6 count in 16 bits only when their bit is set; setting it would be a write.
        if (Register(kRegFan16Bit, fan16)) {
            const bool counts[] = {true, true, true, (fan16 & 0x10) != 0, (fan16 & 0x20) != 0, (fan16 & 0x04) != 0};
            for (int i = 0; i < 6; i++)
                if (counts[i])
                    Add(list, device, {Unit::Rpm, kRegFanLow[i], kRegFanHigh[i], 1, 0},
                        known ? kFanNames[i] : L"Ventilator " + std::to_wstring(i + 1), false);
        }
        LeaveBank0(bank);
        return channels_.empty() ? unreadable : L"";
    }

    void Read(std::vector<Sensor> &list) {
        if (channels_.empty()) return;
        Lock lock(isa_, kWaitMs);
        uint8_t bank = 0;
        const bool ready = lock && EnterBank0(bank);
        for (const Channel &channel : channels_) list[channel.index].value = ready ? Value(channel) : NAN;
        if (ready) LeaveBank0(bank);
    }

private:
    struct Channel {
        Unit unit;
        uint8_t reg;
        uint8_t high;  // fans only
        double scale;  // volts per count
        size_t index;
    };

    // Finds the chip at 0x2E/0x2F and where its environment controller answers. Returns the chip ID.
    // 0x4E is left alone: on some Gigabyte AM5 boards the ITE enter key there hides a second chip.
    uint64_t Detect() {
        if (!module_.Call("ioctl_select_slot", {0})) return 0;
        for (const uint64_t key : {0x87u, 0x01u, 0x55u, 0x55u}) module_.Call("ioctl_pio_outb", {0x2E, key});
        uint64_t chip = 0, base = 0, again = 0;
        module_.Call("ioctl_superio_inw", {0x20}, &chip);
        // find_bars is what lets the module reach the controller's ports.
        if (chip == kIt8689 && module_.Call("ioctl_find_bars", {}) &&
            module_.Call("ioctl_superio_outb", {0x07, 0x04}) &&  // logical device 4: environment controller
            module_.Call("ioctl_superio_inw", {0x60}, &base) && module_.Call("ioctl_superio_inw", {0x60}, &again) &&
            base == again && base >= 0x100 && !(base & 0xF007)) {
            indexPort_ = base + 5;
            dataPort_ = base + 6;
        }
        module_.Call("ioctl_superio_outb", {0x02, 0x02});  // leave configuration mode
        return chip;
    }

    bool Register(uint8_t reg, uint8_t &value) const {
        uint64_t data = 0, index = 0;
        if (!module_.Call("ioctl_pio_outb", {indexPort_, reg}) || !module_.Call("ioctl_pio_inb", {dataPort_}, &data) ||
            !module_.Call("ioctl_pio_inb", {indexPort_}, &index))
            return false;
        value = static_cast<uint8_t>(data);
        return static_cast<uint8_t>(index) == reg;  // else somebody moved the index under us
    }

    // The only register of the controller that is ever written. The index is read back first, so that
    // the value cannot land in another register, a fan's, when somebody else moved the index.
    bool SelectBank(uint8_t value) const {
        uint8_t current = 0;
        return Register(kRegBank, current) && module_.Call("ioctl_pio_outb", {dataPort_, value});
    }

    // Some registers are banked. Bits 5-6 pick the bank; another program's choice is put back after.
    bool EnterBank0(uint8_t &saved) const {
        if (!Register(kRegBank, saved)) return false;
        return !(saved & 0x60) || SelectBank(saved & 0x9F);
    }
    void LeaveBank0(uint8_t saved) const {
        if (saved & 0x60) SelectBank(saved);
    }

    double Value(const Channel &channel) const {
        uint8_t low = 0, high = 0;
        if (!Register(channel.reg, low)) return NAN;
        if (channel.unit == Unit::Celsius) {
            const int celsius = static_cast<int8_t>(low);
            return celsius > 0 && celsius < 127 ? celsius : NAN;
        }
        if (channel.unit == Unit::Volt) return low != 0 && low != 0xFF ? low * channel.scale : NAN;
        if (!Register(channel.high, high)) return NAN;
        const unsigned count = low | (high << 8);
        if (count == 0xFFFF) return 0;  // standing still
        return count > 0x3F ? 1350000.0 / (count * 2) : NAN;
    }

    // Keeps only what reads sensibly now: empty temperature inputs and fan headers are not listed.
    void Add(std::vector<Sensor> &list, const std::wstring &device, Channel channel, const std::wstring &name,
             bool detail) {
        const double value = Value(channel);
        if (std::isnan(value)) return;
        Rank rank = Rank::Voltage;
        if (channel.unit == Unit::Celsius) {
            if (value < 5 || value > 115) return;
            rank = Rank::Temperature;
        } else if (channel.unit == Unit::Rpm) {
            if (value <= 0) return;
            rank = Rank::Fan;
        }
        channel.index = list.size();
        channels_.push_back(channel);
        list.push_back({Group::Board, device, name, channel.unit, rank, detail, value});
    }

    Module module_;
    BusMutex isa_{L"Global\\Access_ISABUS.HTP.Method"};
    uint64_t indexPort_ = 0, dataPort_ = 0;
    std::vector<Channel> channels_;
};

// ---- Memory: the temperature sensor in each DDR5 module's SPD5 hub

constexpr uint64_t kByteData = 2, kWordData = 3;  // SMBus protocol numbers
constexpr uint8_t kMrType = 0x00, kMrCapability = 0x05, kMrPage = 0x0B, kMrSensorConfig = 0x1A, kMrTemperature = 0x31;

double DecodeDimm(uint64_t word) {
    int raw = static_cast<int>(word >> 2) & 0x7FF;  // 11-bit two's complement, 0.25 degrees a step
    if (raw & 0x400) raw -= 0x800;
    const double celsius = raw * 0.25;
    return celsius > 0 && celsius < 125 ? celsius : NAN;
}

class Dimms {
public:
    std::wstring Open(std::vector<Sensor> &list) {
        const std::wstring why = module_.Load(IDR_SMBUSPIIX4, L"SmbusPIIX4");
        if (!why.empty()) return why;
        const wchar_t *const unreadable = L"Temperaturile memoriei nu pot fi citite.";
        Lock lock(smbus_, kOpenWaitMs);
        if (!lock) return kBusy;
        const PortZero port(module_);
        if (!port) return unreadable;
        bool answered = false;  // hubs without a sensor are not a failure
        for (uint8_t address = 0x50; address <= 0x57; address++) {
            uint8_t type0 = 0, type1 = 0, page = 0, capability = 0;
            if (!Byte(address, kMrType, type0) || !Byte(address, kMrType + 1, type1) || !Byte(address, kMrPage, page))
                continue;
            const bool hub = type0 == 0x51 && type1 == 0x18;
            answered = answered || type0 == 0x51;
            if (hub) {
                if (!Byte(address, kMrCapability, capability) || !(capability & 0x02)) continue;
            } else if (type0 != 0 || type1 != 0 || !(page & 0x0F) || (page & 0xF8)) {
                continue;  // some hubs answer zeros for their type while off page 0
            }
            dimms_.push_back({address, list.size()});
            list.push_back({Group::Memory, L"Memorie", L"Temperatură modul " + std::to_wstring(dimms_.size()),
                            Unit::Celsius, Rank::Temperature, false, Celsius(address)});
        }
        due_ = GetTickCount64() + kDimmPeriodMs;
        return dimms_.empty() && !answered ? unreadable : L"";
    }

    void Read(std::vector<Sensor> &list) {
        if (dimms_.empty() || GetTickCount64() < due_) return;
        Lock lock(smbus_, kWaitMs);
        if (!lock) {  // due_ stays, so the next call tries again
            for (const Dimm &dimm : dimms_) list[dimm.index].value = NAN;
            return;
        }
        const PortZero port(module_);
        for (const Dimm &dimm : dimms_) list[dimm.index].value = port ? Celsius(dimm.address) : NAN;
        due_ = GetTickCount64() + kDimmPeriodMs;
    }

private:
    struct Dimm {
        uint8_t address;
        size_t index;
    };

    // The hubs are on port 0 of the chipset's SMBus switch. Whatever was selected is put back.
    class PortZero {
    public:
        explicit PortZero(const Module &module)
            : module_(module), selected_(module.Call("ioctl_piix4_port_sel", {0}, &previous_)) {}
        PortZero(const PortZero &) = delete;
        PortZero &operator=(const PortZero &) = delete;
        ~PortZero() {
            uint64_t ignored = 0;
            if (selected_ && previous_ >= 2 && previous_ <= 4)  // 0 was not changed
                module_.Call("ioctl_piix4_port_sel", {previous_}, &ignored);
        }
        explicit operator bool() const { return selected_; }

    private:
        const Module &module_;
        uint64_t previous_ = 0;
        bool selected_;
    };

    // The only SMBus transfer in the program. The second argument is the direction: always 1, read.
    bool Transfer(uint8_t address, uint8_t command, uint64_t protocol, uint64_t &value) const {
        for (int attempt = 0; attempt < 2; attempt++)
            if (module_.Call("ioctl_smbus_xfer", {address, 1, command, protocol}, &value)) return true;
        return false;
    }

    bool Byte(uint8_t address, uint8_t command, uint8_t &value) const {
        uint64_t raw = 0;
        if (!Transfer(address, command, kByteData, raw)) return false;
        value = static_cast<uint8_t>(raw);
        return true;
    }

    double Celsius(uint8_t address) const {
        uint8_t page = 0, capability = 0, config = 0;
        uint64_t word = 0;
        // Page 0 and one-byte addressing only: changing either would mean writing to the module.
        if (!Byte(address, kMrPage, page) || (page & 0x0F)) return NAN;
        if (!Byte(address, kMrCapability, capability) || !(capability & 0x02)) return NAN;
        if (!Byte(address, kMrSensorConfig, config) || (config & 0x01)) return NAN;  // sensor switched off
        return Transfer(address, kMrTemperature, kWordData, word) ? DecodeDimm(word) : NAN;
    }

    Module module_;
    BusMutex smbus_{L"Global\\Access_SMBUS.HTP.Method"};
    std::vector<Dimm> dimms_;
    ULONGLONG due_ = 0;
};

class ChipProvider final : public Provider {
public:
    void Open(std::vector<Sensor> &list) override {
        try {
            Note(processor_.Open(list));
            Note(mainboard_.Open(list));
            Note(dimms_.Open(list));
        } catch (...) {
        }
    }

    void Read(std::vector<Sensor> &list) override {
        processor_.Read(list);
        mainboard_.Read(list);
        dimms_.Read(list);
    }

    std::wstring Problem() const override { return problem_; }

private:
    void Note(const std::wstring &why) {
        if (problem_.empty()) problem_ = why;
    }

    Processor processor_;
    Mainboard mainboard_;
    Dimms dimms_;
    std::wstring problem_;
};

}  // namespace

std::unique_ptr<Provider> MakeChipProvider() { return std::make_unique<ChipProvider>(); }
