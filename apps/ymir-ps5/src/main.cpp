// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform.hpp"

#include "cheats.hpp"
#include "covers.hpp"
#include "menu.hpp"
#include "unlock.hpp"
#if Ymir_FF_HOST_CD_DRIVES
#include "disc_launcher.hpp"
#endif

#include <ymir/db/game_db.hpp>
#include <ymir/hw/cart/cart_impl_dram.hpp>
#include <ymir/media/host_cd.hpp>
#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/clocks.hpp>
#include <ymir/sys/saturn.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

extern "C" int sceSystemServiceHideSplashScreen();
extern "C" int sceSystemServiceLoadExec(const char *path, const char **arguments);

namespace {

namespace fs = std::filesystem;
using Button = ymir::peripheral::Button;
using ymir::media::DriveState;
using ps5::MenuHint;
using ps5::MenuIcon;

bool LoadBIOS(ymir::Saturn &saturn, const fs::path &path, const fs::path &backup) {
    auto rom = std::make_unique<std::array<uint8, ymir::sys::kIPLSize>>();
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(rom->data()), rom->size()) ||
        file.peek() != std::ifstream::traits_type::eof()) {
        return false;
    }
    saturn.LoadIPL(*rom);

    std::error_code error;
    saturn.LoadInternalBackupMemoryImage(backup, false, error);
    return true;
}

std::string MountUSB(ymir::Saturn &saturn) {
    const auto mount = [&saturn](const std::vector<ymir::media::host::HostDriveInfo> &drives) {
        for (bool discPresent : {true, false}) {
            for (const auto &drive : drives) {
                if ((drive.driveState == DriveState::MediaPresent) != discPresent) {
                    continue;
                }
                if (saturn.OpenHostCDDrive(drive.path, true)) {
                    return true;
                }
            }
        }
        return false;
    };

    auto drives = ymir::media::host::EnumerateHostCDDrives();
    if (mount(drives)) {
        return {};
    }

    // A title started from the dashboard can be sandboxed away from the CAM
    // devices. The service runs from the ELF loader and opens the reader with
    // its own process permissions, so retry through it when direct access fails.
#if Ymir_FF_HOST_CD_DRIVES
    if (ps5::EnsureDiscService()) {
        drives = ymir::media::host::EnumerateHostCDDrives();
        if (mount(drives)) {
            return {};
        }
    }
#endif

    return drives.empty() ? "No accessible USB optical drive."
                          : "Reader found, but no readable Saturn game disc.";
}

struct Binding {
    ps5::PadButton physical;
    const char *name;
    Button saturn;
    const char *label;
};

// The order of the default pairs is part of the controls.cfg format.
constexpr Binding kBindings[] = {
    {ps5::Cross, "Cross", Button::A, "Saturn A"},
    {ps5::Circle, "Circle", Button::B, "Saturn B"},
    {ps5::R1, "R1", Button::C, "Saturn C"},
    {ps5::Square, "Square", Button::X, "Saturn X"},
    {ps5::Triangle, "Triangle", Button::Y, "Saturn Y"},
    {ps5::L1, "L1", Button::Z, "Saturn Z"},
    {ps5::L2, "L2", Button::L, "Saturn L"},
    {ps5::R2, "R2", Button::R, "Saturn R"},
    {ps5::Options, "Options", Button::Start, "Saturn Start"},
};
static_assert(std::size(kBindings) == ps5::kDefaultButtons.size());

Button MapButtons(uint32_t buttons, const ps5::ButtonMap &map) {
    Button report = Button::Default;
    if (buttons & ps5::Up) report &= ~Button::Up;
    if (buttons & ps5::Right) report &= ~Button::Right;
    if (buttons & ps5::Down) report &= ~Button::Down;
    if (buttons & ps5::Left) report &= ~Button::Left;
    for (size_t i = 0; i < map.size(); ++i) {
        if (buttons & kBindings[map[i]].physical) {
            report &= ~kBindings[i].saturn;
        }
    }
    return report;
}

bool LoadDiscImage(const fs::path &path, ymir::media::Disc &disc) {
    try {
        return ymir::media::LoadDisc(path, disc, false, [](auto, const std::string &) {});
    } catch (const fs::filesystem_error &) {
        return false;
    }
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

enum class Page {
    Home, Game, Images, Discs, Cartridge, Cheats, Video, Audio, Mapping, Saves, Slots, Slot, Memory, Confirm, Controls
};
enum class HomeOption { BootUSB, Library, BootBIOS, Cartridge, Video, Audio, Mapping, Saves, Exit };
enum class GameOption { Resume, Close, Restart, Cheats, Cartridge, Save, Load, Exit, Video, Audio, Mapping, Saves, Discs };
enum class StateAction { Manage, Save, Load };

constexpr std::array kResolutionLabels{"1080p", "1440p", "4K (2160p)", "Native"};
constexpr std::array kAspectLabels{"4:3", "16:9", "16:10", "Square pixels"};
constexpr std::array kCartridgeLabels{"Automatic", "No cartridge", "1 MiB RAM", "4 MiB RAM"};
static_assert(kCartridgeLabels.size() == size_t(ps5::CartridgeMode::Count));

ymir::cart::CartType ResolveCartridge(ps5::CartridgeMode mode, const ymir::Saturn &saturn) {
    using Mode = ps5::CartridgeMode;
    using Cart = ymir::cart::CartType;
    switch (mode) {
    case Mode::RAM1MiB: return Cart::DRAM8Mbit;
    case Mode::RAM4MiB: return Cart::DRAM32Mbit;
    case Mode::Automatic: {
        const auto &cd = saturn.GetCDInterface();
        if (cd.HasDisc() && cd.GetDiscHeader().IsValid()) {
            const auto *info = ymir::db::GetGameInfo(cd.GetDiscHeader().productNumber, saturn.GetDiscHash());
            if (info && info->GetCartridge() == ymir::db::Cartridge::DRAM8Mbit) {
                return Cart::DRAM8Mbit;
            }
            if (info && info->GetCartridge() == ymir::db::Cartridge::DRAM32Mbit) {
                return Cart::DRAM32Mbit;
            }
        }
        return Cart::None;
    }
    default: return Cart::None;
    }
}

const char *CartridgeLabel(ymir::cart::CartType type) {
    using Cart = ymir::cart::CartType;
    switch (type) {
    case Cart::None: return "No cartridge";
    case Cart::DRAM8Mbit: return "1 MiB RAM";
    case Cart::DRAM32Mbit: return "4 MiB RAM";
    case Cart::DRAM48Mbit: return "6 MiB RAM";
    case Cart::BackupMemory: return "Backup memory";
    case Cart::ROM: return "ROM cartridge";
    }
    return "Unknown cartridge";
}

std::string VideoProfile(const ps5::VideoSettings &settings) {
    return std::string(kResolutionLabels[unsigned(settings.resolution)]) + " · " +
           kAspectLabels[unsigned(settings.aspect)];
}

class Frontend {
public:
    Frontend()
        : m_settings(m_storage.ReadVideoSettings())
        , m_maps(m_storage.ReadButtonMaps())
        , m_audioSettings(m_storage.ReadAudioSettings())
        , m_cartridgeMode(m_storage.ReadCartridgeMode())
        , m_saturn(std::make_unique<ymir::Saturn>()) {}

    int Run();

private:
    bool EnsureBIOS();
    void BootBIOS();
    bool Boot(const fs::path &source);
    void FinishBoot(std::string game);
    bool QueueDiscChange(size_t index);
    void UpdateDiscChange();
    void CloseGame();
    void Resume();
    void OpenMenu();
    bool PollMedia();
    void InsertBootCartridge();
    double CoreHz() const;

    void SetPage(Page page);
    void BuildRows();
    void Input(uint32_t held, uint32_t pressed);
    void Activate(int delta = 1);
    void Back();
    void OpenLibrary();
    void Browse(const fs::path &directory);
    void UpdateCovers();
    void ChangeVideo(int direction);
    void SaveMapping();
    void ChangeAudio(int direction);
    void SaveState();
    void LoadState();
    void Ask(std::string question, std::function<std::string()> action);
    void Status(std::string text);

    ps5::Storage m_storage;
    ps5::VideoSettings m_settings;
    ps5::ButtonMaps m_maps;
    size_t m_player = 0;
    bool m_listening = false;
    ps5::AudioSettings m_audioSettings;
    ps5::CartridgeMode m_cartridgeMode;
    ps5::MenuCanvas m_menu;
    ps5::Video m_video;
    ps5::Pads m_pads;
    ps5::Audio m_audio;
    std::array<Button, 2> m_saturnButtons{Button::Default, Button::Default};
    std::unique_ptr<ymir::Saturn> m_saturn;
    ps5::Cheats m_cheats;
    std::vector<fs::path> m_playlist;
    size_t m_currentDisc = 0;
    bool m_autoDiscSwap = false;
    bool m_guestOpenedTray = false;
    struct DiscChange {
        ymir::media::Disc image;
        size_t index;
        unsigned openFrames;
    };
    std::optional<DiscChange> m_discChange;
    std::future<std::string> m_usbMount;
    Clock::time_point m_usbStarted{};
    bool m_usbFrameShown = false;

    bool m_hasBIOS = false;
    bool m_started = false;
    bool m_menuOpen = true;
    bool m_running = true;
    bool m_dirty = true;
    bool m_menuPresented = false;
    Clock::time_point m_lastMenuPresent{};
    bool m_waitForRelease = false;
    DriveState m_driveState = DriveState::Unknown;
    std::string m_game;
    Clock::time_point m_emuDeadline{};

    Page m_page = Page::Home;
    Page m_returnPage = Page::Home;
    Page m_controlsReturnPage = Page::Home;
    size_t m_controlsReturnSelection = 0;
    size_t m_selected = 0;
    unsigned m_slot = 1;
    StateAction m_stateAction = StateAction::Manage;
    std::string m_title;
    std::string m_detail;
    std::string m_status;
    std::vector<ps5::MenuRow> m_rows;
    std::function<std::string()> m_confirm;
    fs::path m_directory;
    fs::path m_browserRoot;
    std::vector<ps5::ImageEntry> m_images;
    struct LibraryCovers {
        size_t generation = 0;
        size_t first = 0;
        std::vector<ps5::CoverImage> images;
    };
    size_t m_libraryGeneration = 1;
    LibraryCovers m_libraryCovers;
    std::future<LibraryCovers> m_coverTask;
    std::vector<ymir::bup::BackupFileInfo> m_memoryFiles;
    uint32_t m_repeatDirection = 0;
    Clock::time_point m_nextRepeat{};
};

bool Frontend::EnsureBIOS() {
    if (m_hasBIOS) {
        return true;
    }
    const auto bios = ps5::FindBIOS();
    m_hasBIOS = !bios.empty() && LoadBIOS(*m_saturn, bios, m_storage.BackupPath());
    if (!m_hasBIOS) {
        Status("Expected a readable 512 KiB Saturn BIOS at " +
               (fs::path{ps5::kBIOSDirectory} / ps5::kBIOSFilename).string());
        return false;
    }
    ymir::smpc::PersistentSMPCData settings{};
    if (m_storage.ReadSystemSettings(settings)) {
        m_saturn->SMPC.LoadPersistentData(settings);
    }
    m_saturn->SMPC.SetPersistDataCallback({&m_storage,
        [](const ymir::smpc::PersistentSMPCData &data, void *context) {
            static_cast<const ps5::Storage *>(context)->WriteSystemSettings(data);
        }});
    return true;
}

bool Frontend::Boot(const fs::path &source) {
    if (!EnsureBIOS()) {
        return false;
    }

    if (source.empty()) {
        m_usbStarted = Clock::now();
        m_usbFrameShown = false;
        m_usbMount = std::async(std::launch::async, [this] { return MountUSB(*m_saturn); });
        return true;
    }

    std::vector<fs::path> playlist;
    if (ps5::IsDiscPlaylist(source)) {
        std::string error;
        playlist = ps5::ReadDiscPlaylist(source, error);
        if (playlist.empty()) {
            Status(std::move(error));
            return false;
        }
    }
    const auto &image = playlist.empty() ? source : playlist.front();
    ymir::media::Disc disc;
    if (!LoadDiscImage(image, disc)) {
        Status("Could not open the disc image. Check its format and companion files.");
        return false;
    }
    m_playlist = std::move(playlist);
    m_currentDisc = 0;
    m_autoDiscSwap = false;
    m_saturn->LoadDisc(std::move(disc));
    FinishBoot(source.filename().string());
    return true;
}

bool Frontend::QueueDiscChange(size_t index) {
    if (m_discChange || index >= m_playlist.size() || index == m_currentDisc) {
        return false;
    }
    ymir::media::Disc disc;
    if (!LoadDiscImage(m_playlist[index], disc)) {
        Status("Could not open disc " + std::to_string(index + 1) + ". Check the image and its companion files.");
        return false;
    }

    // Let the running game observe an open lid before the new image is inserted.
    constexpr unsigned trayOpenFrames = 20;
    if (!m_saturn->IsTrayOpen()) {
        m_saturn->OpenTray();
    }
    m_discChange.emplace(DiscChange{std::move(disc), index, trayOpenFrames});
    return true;
}

void Frontend::UpdateDiscChange() {
    const bool guestOpenedTray = std::exchange(m_guestOpenedTray, false);
    if (m_discChange) {
        if (--m_discChange->openFrames == 0) {
            m_saturn->EjectDisc();
            m_saturn->LoadDisc(std::move(m_discChange->image));
            if (m_saturn->IsTrayOpen()) {
                m_saturn->CloseTray();
            }
            m_currentDisc = m_discChange->index;
            m_discChange.reset();
            PollMedia();
        }
    } else if (guestOpenedTray && m_autoDiscSwap && m_currentDisc + 1 < m_playlist.size()) {
        if (!QueueDiscChange(m_currentDisc + 1)) {
            m_autoDiscSwap = false;
            m_saturn->CloseTray();
            const auto error = m_status;
            OpenMenu();
            SetPage(Page::Discs);
            Status(error);
        }
    }
}

void Frontend::BootBIOS() {
    if (EnsureBIOS()) {
        m_saturn->EjectDisc();
        m_saturn->UsePreferredRegion();
        FinishBoot("Saturn BIOS");
    }
}

void Frontend::FinishBoot(std::string game) {
    m_discChange.reset();
    m_guestOpenedTray = false;
    m_game = std::move(game);
    InsertBootCartridge();
    m_saturn->Reset(true);
    m_cheats.UpdateDisc(*m_saturn, true);
    m_video.ClearGameFrame();
    m_driveState = DriveState::Unknown;
    m_started = true;
    Resume();
}

void Frontend::CloseGame() {
    m_discChange.reset();
    m_guestOpenedTray = false;
    m_playlist.clear();
    m_currentDisc = 0;
    m_autoDiscSwap = false;
    m_saturn->EjectDisc();
    m_saturn->RemoveCartridge();
    m_cheats.UpdateDisc(*m_saturn);
    m_video.ClearGameFrame();
    m_driveState = DriveState::Unknown;
    m_game.clear();
    m_started = false;
    OpenMenu();
}

void Frontend::Resume() {
    m_audio.Clear();
    m_menuOpen = false;
    m_waitForRelease = true;
    m_emuDeadline = Clock::now();
}

void Frontend::OpenMenu() {
    m_audio.Clear();
    m_saturnButtons.fill(Button::Default);
    m_menuOpen = true;
    SetPage(m_started ? Page::Game : Page::Home);
}

void Frontend::InsertBootCartridge() {
    using Cart = ymir::cart::CartType;
    const auto wanted = ResolveCartridge(m_cartridgeMode, *m_saturn);
    if (wanted == m_saturn->GetCartridge().GetType()) {
        return;
    }
    switch (wanted) {
    case Cart::DRAM8Mbit: m_saturn->InsertCartridge<ymir::cart::DRAM8MbitCartridge>(); break;
    case Cart::DRAM32Mbit: m_saturn->InsertCartridge<ymir::cart::DRAM32MbitCartridge>(); break;
    default: m_saturn->RemoveCartridge(); break;
    }
}

bool Frontend::PollMedia() {
    if (!m_started) {
        return false;
    }
    const auto &cd = m_saturn->GetCDInterface();
    const auto state = cd.PollDriveState();
    const bool discChanged = m_cheats.UpdateDisc(*m_saturn);
    if (state == m_driveState && !discChanged) {
        return false;
    }
    if (state == DriveState::MediaPresent && cd.GetDiscHeader().IsValid()) {
        m_saturn->AutodetectRegion();
        m_game = cd.GetDiscHeader().gameTitle;
    }
    m_driveState = state;
    return true;
}

double Frontend::CoreHz() const {
    const bool pal = m_saturn->GetVideoStandard() == ymir::core::config::sys::VideoStandard::PAL;
    return pal ? ymir::sys::kPALFrameRate : ymir::sys::kNTSCFrameRate;
}

void Frontend::Status(std::string text) {
    m_status = std::move(text);
    m_dirty = true;
}

void Frontend::SetPage(Page page) {
    m_page = page;
    m_selected = 0;
    m_status.clear();
    BuildRows();
}

void Frontend::BuildRows() {
    m_rows.clear();
    m_detail.clear();

    switch (m_page) {
    case Page::Home:
        m_title = "Home";
        m_detail = "Choose a disc or start the Saturn BIOS.";
        m_rows = {{"Boot USB disc", "Optical drive", true, MenuIcon::Disc},
                  {"Game library", "CHD, CUE, CCD, MDS, ISO, M3U", true, MenuIcon::Folder},
                  {"Boot Saturn BIOS", "Without a disc", true, MenuIcon::Play},
                  {"RAM cartridge", kCartridgeLabels[size_t(m_cartridgeMode)], true, MenuIcon::Cartridge},
                  {"Video settings", VideoProfile(m_settings), true, MenuIcon::Video},
                  {"Audio settings", "", true, MenuIcon::Audio},
                  {"Button mapping", "Player 1 / Player 2", true, MenuIcon::DPad},
                  {"Saved games", "", true, MenuIcon::Save},
                  {"Exit YmirPS5", "", true, MenuIcon::Exit}};
        break;
    case Page::Game: {
        const bool hasStates = !m_storage.StatePath(*m_saturn, 1).empty();
        const auto cheatCount = m_cheats.Entries().size();
        std::string cheatDetail =
            m_cheats.HasIdentifiedDisc() ? "No codes for this disc" : "Requires an identified disc";
        if (cheatCount) {
            cheatDetail = std::to_string(m_cheats.EnabledCount()) + " enabled";
        }
        const char *stateDetail = hasStates ? "" : "Requires an identified disc";
        m_title = "Game menu";
        m_detail = m_game;
        m_rows = {{"Resume", "", true, MenuIcon::Play},
                  {"Close game", "Return to Home", true, MenuIcon::Folder},
                  {"Restart game", "", true, MenuIcon::Play},
                  {"Cheats", cheatDetail, cheatCount != 0, MenuIcon::Cheats},
                  {"RAM cartridge", CartridgeLabel(m_saturn->GetCartridge().GetType()), true, MenuIcon::Cartridge},
                  {"Save state", stateDetail, hasStates, MenuIcon::Save},
                  {"Load state", stateDetail, hasStates, MenuIcon::Save},
                  {"Exit YmirPS5", "Return to the PS5 home screen", true, MenuIcon::Exit},
                  {"Video settings", VideoProfile(m_settings), true, MenuIcon::Video},
                  {"Audio settings", "", true, MenuIcon::Audio},
                  {"Button mapping", "Player 1 / Player 2", true, MenuIcon::DPad},
                  {"Saved games", "", true, MenuIcon::Save}};
        if (m_playlist.size() > 1) {
            m_rows.push_back({"Change disc", std::to_string(m_currentDisc + 1) + " / " +
                                                 std::to_string(m_playlist.size()), true, MenuIcon::Disc});
        }
        break;
    }
    case Page::Discs: {
        m_title = "Change disc";
        m_detail = m_discChange ? "Disc change in progress. Resume to finish." : m_game;
        const bool hasNext = m_currentDisc + 1 < m_playlist.size();
        m_rows = {{"Next disc", "", !m_discChange && hasNext, MenuIcon::Disc},
                  {"Automatic disc change", m_autoDiscSwap ? "On" : "Off", !m_discChange}};
        for (size_t index = 0; index < m_playlist.size(); ++index) {
            m_rows.push_back({m_playlist[index].filename().string(), index == m_currentDisc ? "Inserted" : "",
                              !m_discChange && index != m_currentDisc, MenuIcon::Disc});
        }
        break;
    }
    case Page::Cartridge:
        m_title = "RAM cartridge";
        m_detail = m_started ? std::string("Inserted  ") + CartridgeLabel(m_saturn->GetCartridge().GetType()) +
                                  "  /  Changes apply on restart"
                            : "Applied when starting the Saturn.";
        for (const auto *label : kCartridgeLabels) {
            const auto mode = ps5::CartridgeMode(m_rows.size());
            const auto value = mode == m_cartridgeMode ? "Selected" : "";
            m_rows.push_back({label, value});
        }
        break;
    case Page::Cheats:
        m_title = "Cheats";
        m_detail = m_cheats.Entries().empty() ? "No codes for this disc" : m_game;
        for (const auto &entry : m_cheats.Entries()) {
            m_rows.push_back({std::string(entry.name), entry.enabled ? "On" : "Off"});
        }
        break;
    case Page::Images:
        m_title = "Game library";
        m_detail = m_directory.empty() ? "Choose a storage location." : m_directory.string();
        for (const auto &entry : m_images) {
            m_rows.push_back({entry.folder ? entry.path.filename().string() : entry.path.stem().string(),
                              m_directory.empty() ? entry.path.parent_path().string() :
                              entry.folder ? "Folder" : entry.path.extension().string(), true,
                              entry.folder ? MenuIcon::Folder : MenuIcon::Disc});
        }
        break;
    case Page::Video: {
        m_title = "Video settings";
        m_detail = "Menu output  " + m_video.Description();
        const bool upscale = m_settings.resolution != ps5::Resolution::Native;
        const bool hasGpu = m_video.HasGpu();
        const char *fsrValue = !upscale ? "Choose an upscale mode" : m_settings.fsr ? "On" : "Off";
        m_rows = {{"Output resolution", kResolutionLabels[unsigned(m_settings.resolution)]},
                  {"Aspect ratio", kAspectLabels[unsigned(m_settings.aspect)]},
                  {"AMD FSR 1", hasGpu ? fsrValue : "Requires Vulkan", hasGpu && upscale},
                  {"FSR 3 frame generation",
                   hasGpu ? (m_settings.frameGen ? (m_settings.frameGen == 1 ? "x2" : "x4") : "Off") : "Requires Vulkan",
                   hasGpu}};
        break;
    }
    case Page::Audio:
        m_title = "Audio settings";
        m_rows = {{"Game volume", std::to_string(m_audioSettings.gameVolume) + "%"},
                  {"Menu sounds", std::to_string(m_audioSettings.menuVolume) + "%"},
                  {"Mute all", m_audioSettings.mute ? "On" : "Off"}};
        break;
    case Page::Saves: {
        const bool hasStates = !m_storage.StatePath(*m_saturn, 1).empty();
        m_title = "Saved games";
        m_detail = m_started ? m_game : "";
        m_rows = {{"Save states", hasStates ? "5 slots per disc" : "Requires an identified disc", hasStates},
                  {"Saturn backup memory", ""}};
        break;
    }
    case Page::Slots:
        switch (m_stateAction) {
        case StateAction::Manage: m_title = "Save states"; break;
        case StateAction::Save: m_title = "Save state"; break;
        case StateAction::Load: m_title = "Load state"; break;
        }
        m_detail = m_game;
        for (unsigned slot = 1; slot <= 5; ++slot) {
            std::error_code error;
            const bool occupied = fs::is_regular_file(m_storage.StatePath(*m_saturn, slot), error);
            m_rows.push_back({"Slot " + std::to_string(slot), occupied ? "Saved" : "Empty",
                              m_stateAction != StateAction::Load || occupied});
        }
        break;
    case Page::Slot: {
        std::error_code error;
        const bool occupied = fs::is_regular_file(m_storage.StatePath(*m_saturn, m_slot), error);
        m_title = "Slot " + std::to_string(m_slot);
        m_detail = m_game;
        m_rows = {{"Save state", occupied ? "Overwrite" : "Empty"},
                  {"Load state", "", occupied},
                  {"Delete state", "", occupied}};
        break;
    }
    case Page::Memory: {
        auto &memory = m_saturn->mem.GetInternalBackupRAM();
        m_memoryFiles = memory.List();
        std::error_code error;
        const auto transferPath = m_storage.MemoryTransferPath();
        const bool hasTransfer = !transferPath.empty() && fs::is_regular_file(transferPath, error);
        m_title = "Saturn backup memory";
        m_detail = "Blocks used  " + std::to_string(memory.GetUsedBlocks()) + " / " +
                   std::to_string(memory.GetTotalBlocks());
        m_rows = {{"Export backup memory", "memory-transfer.bin", !transferPath.empty()},
                  {"Import backup memory", "memory-transfer.bin", hasTransfer}};
        for (const auto &file : m_memoryFiles) {
            m_rows.push_back({file.header.filename, std::to_string(file.numBlocks) + " blocks  /  Delete"});
        }
        break;
    }
    case Page::Confirm: m_rows = {{"Cancel", ""}, {"Confirm", ""}}; break;
    case Page::Mapping: {
        const auto &map = m_maps[m_player];
        m_title = "Button mapping  /  Player " + std::to_string(m_player + 1);
        m_detail = m_listening ? "Press a button on controller 1 to swap."
                               : "Select a Saturn button to swap its assignment.";
        m_rows.push_back({"Controller", "Player " + std::to_string(m_player + 1), true, MenuIcon::DPad});
        for (size_t i = 0; i < map.size(); ++i) {
            const bool waiting = m_listening && m_selected == i + 1;
            m_rows.push_back({kBindings[i].label, waiting ? "Press a button..." : kBindings[map[i]].name});
        }
        m_rows.push_back({"Restore defaults", "This player only"});
        break;
    }
    case Page::Controls:
        m_title = "DualSense controls";
        m_detail = "Change Saturn controls in Button mapping.";
        m_rows = {{"Accept", "", false, MenuIcon::Cross},
                  {"Back", "", false, MenuIcon::Circle},
                  {"Game library", "", false, MenuIcon::Square},
                  {"Controls", "", false, MenuIcon::Triangle},
                  {"Move  /  Saturn D-pad", "D-pad or left stick", false, MenuIcon::DPad},
                  {"Change page", "L1 and R1", false},
                  {"Game menu", "Touchpad or L3 + R3", false}};
        break;
    }
    if (!m_rows.empty()) {
        m_selected = std::min(m_selected, m_rows.size() - 1);
    }
    m_dirty = true;
}

void Frontend::OpenLibrary() {
    const auto roots = ps5::ImageRoots();
    m_directory.clear();
    Browse(roots.empty() ? fs::path{} : roots.front().path);
}

void Frontend::Browse(const fs::path &directory) {
    std::error_code error;
    auto entries = directory.empty() ? ps5::ImageRoots() : ps5::ListImages(directory, error);
    if (error) {
        Status("Could not open this folder  " + directory.string());
        return;
    }
    if (directory.empty()) {
        m_browserRoot.clear();
    } else if (m_directory.empty()) {
        m_browserRoot = directory;
    }
    m_directory = directory;
    m_images = std::move(entries);
    ++m_libraryGeneration;
    m_libraryCovers = {};
    SetPage(Page::Images);
}

void Frontend::UpdateCovers() {
    if (m_coverTask.valid() && m_coverTask.wait_for(0s) == std::future_status::ready) {
        auto covers = m_coverTask.get();
        if (covers.generation == m_libraryGeneration) {
            m_libraryCovers = std::move(covers);
            m_dirty = true;
        }
    }
    const size_t first = m_selected / ps5::kLibraryPageSize * ps5::kLibraryPageSize;
    if (m_page != Page::Images || m_coverTask.valid() || m_images.empty() || m_directory.empty() ||
        (m_libraryCovers.generation == m_libraryGeneration && m_libraryCovers.first == first)) {
        return;
    }

    const size_t end = std::min(first + ps5::kLibraryPageSize, m_images.size());
    std::vector<ps5::ImageEntry> entries(m_images.begin() + first, m_images.begin() + end);
    m_coverTask = std::async(std::launch::async, [entries = std::move(entries), first, generation = m_libraryGeneration] {
        LibraryCovers covers{generation, first, {}};
        for (const auto &entry : entries) {
            covers.images.push_back(entry.folder ? ps5::CoverImage{} : ps5::FindCover(entry.path));
        }
        return covers;
    });
}

void Frontend::ChangeVideo(int direction) {
    auto settings = m_settings;
    switch (m_selected) {
    case 0: {
        constexpr int count = int(ps5::Resolution::Count);
        settings.resolution = ps5::Resolution((int(settings.resolution) + count + direction) % count);
        break;
    }
    case 1: {
        constexpr int count = int(ps5::Aspect::Count);
        settings.aspect = ps5::Aspect((int(settings.aspect) + count + direction) % count);
        break;
    }
    case 2: settings.fsr = !settings.fsr; break;
    case 3: {
        constexpr std::array<unsigned, 3> modes{0, 1, 3};
        const auto index = std::ranges::find(modes, settings.frameGen) - modes.begin();
        settings.frameGen = modes[(index + 3 + direction) % 3];
        break;
    }
    }
    m_settings = settings;
    const bool saved = m_storage.WriteVideoSettings(m_settings);
    BuildRows();
    if (!saved) {
        Status("Settings applied for this session. Could not save them to storage.");
    } else if (m_selected == 3 && m_settings.frameGen) {
        Status("Frame generation depends on the refresh rate and the game's frame rate.");
    } else {
        Status("");
    }
}

void Frontend::ChangeAudio(int direction) {
    const auto adjust = [direction](unsigned volume) {
        return static_cast<unsigned>(std::clamp(int(volume) + 10 * direction, 0, 100));
    };
    switch (m_selected) {
    case 0: m_audioSettings.gameVolume = adjust(m_audioSettings.gameVolume); break;
    case 1: m_audioSettings.menuVolume = adjust(m_audioSettings.menuVolume); break;
    case 2: m_audioSettings.mute = !m_audioSettings.mute; break;
    }
    m_audio.SetSettings(m_audioSettings);
    m_audio.PlayMenuSound(ps5::MenuSound::Confirm);
    const bool saved = m_storage.WriteAudioSettings(m_audioSettings);
    BuildRows();
    Status(saved ? "" : "Settings applied for this session. Could not save them to storage.");
}

void Frontend::SaveMapping() {
    m_listening = false;
    BuildRows();
    Status(m_storage.WriteButtonMaps(m_maps) ? "Mapping saved." : "Mapping applied for this session only.");
}

void Frontend::SaveState() {
    if (m_discChange) {
        Status("Resume to finish changing discs before saving.");
        return;
    }
    const auto path = m_storage.StatePath(*m_saturn, m_slot);
    if (path.empty()) {
        Status("The current disc is unavailable.");
        return;
    }

    const auto save = [this]() -> std::string {
        return m_storage.SaveState(*m_saturn, m_slot) ? "State saved." : "Could not save the state.";
    };
    std::error_code error;
    if (fs::is_regular_file(path, error)) {
        Ask("Overwrite this save state?", save);
    } else {
        const auto message = save();
        BuildRows();
        Status(message);
    }
}

void Frontend::LoadState() {
    Ask("Load this save state?", [this] {
        if (!m_storage.LoadState(*m_saturn, m_slot)) {
            return std::string("This state could not be read or is incompatible with the current disc or BIOS.");
        }
        m_discChange.reset();
        m_guestOpenedTray = false;
        m_video.ClearGameFrame();
        Resume();
        return std::string("State loaded.");
    });
}

void Frontend::Ask(std::string question, std::function<std::string()> action) {
    m_returnPage = m_page;
    m_confirm = std::move(action);
    SetPage(Page::Confirm);
    m_title = std::move(question);
}

void Frontend::Activate(int delta) {
    if (m_rows.empty() || !m_rows[m_selected].enabled) {
        return;
    }
    if (m_page != Page::Audio) {
        m_audio.PlayMenuSound(ps5::MenuSound::Confirm);
    }

    switch (m_page) {
    case Page::Home: {
        switch (static_cast<HomeOption>(m_selected)) {
        case HomeOption::BootUSB: Boot({}); break;
        case HomeOption::Library: OpenLibrary(); break;
        case HomeOption::BootBIOS: BootBIOS(); break;
        case HomeOption::Cartridge:
            SetPage(Page::Cartridge);
            m_selected = size_t(m_cartridgeMode);
            break;
        case HomeOption::Video: SetPage(Page::Video); break;
        case HomeOption::Mapping: SetPage(Page::Mapping); break;
        case HomeOption::Audio: SetPage(Page::Audio); break;
        case HomeOption::Saves: SetPage(Page::Saves); break;
        case HomeOption::Exit: m_running = false; break;
        }
        break;
    }
    case Page::Game:
        switch (static_cast<GameOption>(m_selected)) {
        case GameOption::Resume: Resume(); break;
        case GameOption::Close:
            Ask("Close the game and return to Home?", [this] {
                CloseGame();
                return std::string{};
            });
            break;
        case GameOption::Restart:
            Ask("Restart the current game?", [this] {
                FinishBoot(m_game);
                return std::string{};
            });
            break;
        case GameOption::Cheats: SetPage(Page::Cheats); break;
        case GameOption::Cartridge:
            SetPage(Page::Cartridge);
            m_selected = size_t(m_cartridgeMode);
            break;
        case GameOption::Save:
        case GameOption::Load:
            m_stateAction = static_cast<GameOption>(m_selected) == GameOption::Save ? StateAction::Save : StateAction::Load;
            SetPage(Page::Slots);
            break;
        case GameOption::Exit:
            Ask("Exit YmirPS5?", [this] {
                m_running = false;
                return std::string{};
            });
            break;
        case GameOption::Video: SetPage(Page::Video); break;
        case GameOption::Mapping: SetPage(Page::Mapping); break;
        case GameOption::Audio: SetPage(Page::Audio); break;
        case GameOption::Saves: SetPage(Page::Saves); break;
        case GameOption::Discs: SetPage(Page::Discs); break;
        }
        break;
    case Page::Images:
        if (m_images[m_selected].folder) {
            const auto path = m_images[m_selected].path;
            Browse(path);
        } else {
            Boot(m_images[m_selected].path);
        }
        break;
    case Page::Discs:
        if (m_selected == 1) {
            m_autoDiscSwap = !m_autoDiscSwap;
            BuildRows();
        } else if (QueueDiscChange(m_selected == 0 ? m_currentDisc + 1 : m_selected - 2)) {
            Resume();
        }
        break;
    case Page::Video: ChangeVideo(delta); break;
    case Page::Audio: ChangeAudio(delta); break;
    case Page::Mapping:
        if (m_selected == 0) {
            m_player = 1 - m_player;
            SetPage(Page::Mapping);
        } else if (m_selected == m_rows.size() - 1) {
            m_maps[m_player] = ps5::kDefaultButtons;
            SaveMapping();
        } else {
            m_listening = true;
            Status("");
            BuildRows();
        }
        break;
    case Page::Cartridge: {
        m_cartridgeMode = ps5::CartridgeMode(m_selected);
        const bool saved = m_storage.WriteCartridgeMode(m_cartridgeMode);
        BuildRows();
        if (!saved) {
            Status("Could not save. Applies on boot or restart in this session.");
        } else {
            Status(m_started ? "Saved. Restart to apply." : "");
        }
        break;
    }
    case Page::Cheats:
        m_cheats.Toggle(m_selected);
        BuildRows();
        break;
    case Page::Saves:
        if (m_selected == 0) {
            m_stateAction = StateAction::Manage;
            SetPage(Page::Slots);
        } else if (EnsureBIOS()) {
            SetPage(Page::Memory);
        }
        break;
    case Page::Slots:
        m_slot = unsigned(m_selected) + 1;
        switch (m_stateAction) {
        case StateAction::Manage: SetPage(Page::Slot); break;
        case StateAction::Save: SaveState(); break;
        case StateAction::Load: LoadState(); break;
        }
        break;
    case Page::Slot:
        if (m_selected == 0) {
            SaveState();
        } else if (m_selected == 1) {
            LoadState();
        } else {
            const auto path = m_storage.StatePath(*m_saturn, m_slot);
            Ask("Delete this save state?", [path] {
                std::error_code removalError;
                return fs::remove(path, removalError) ? "State deleted." : "Could not delete the state.";
            });
        }
        break;
    case Page::Memory:
        if (m_selected == 0) {
            const auto path = m_storage.MemoryTransferPath();
            const auto doExport = [this, path]() -> std::string {
                return m_storage.ExportMemory(*m_saturn) ? "Backup memory exported to " + path.string()
                                                         : "Could not export backup memory.";
            };
            std::error_code error;
            if (fs::exists(path, error)) {
                Ask("Overwrite the export?", doExport);
            } else {
                const auto message = doExport();
                BuildRows();
                Status(message);
            }
        } else if (m_selected == 1) {
            Ask("Replace Saturn backup memory?", [this] {
                return m_storage.ImportMemory(*m_saturn) ? "Backup memory imported."
                                                         : "The backup memory file is invalid or inaccessible.";
            });
        } else {
            const auto file = m_memoryFiles[m_selected - 2].header.filename;
            Ask("Delete " + file + "?", [this, file] {
                return m_saturn->mem.GetInternalBackupRAM().Delete(file) ? "Save deleted."
                                                                         : "Save not found.";
            });
        }
        break;
    case Page::Confirm: {
        // Return before running the action so it can change pages or resume gameplay.
        const bool accepted = m_selected == 1;
        auto action = std::move(m_confirm);
        m_confirm = {};
        SetPage(m_returnPage);
        if (accepted && action) {
            auto message = action();
            if (m_menuOpen && m_running) {
                BuildRows();
                Status(std::move(message));
            }
        }
        break;
    }
    case Page::Controls: break;
    }
}

void Frontend::Back() {
    switch (m_page) {
    case Page::Home: break;
    case Page::Game: Resume(); break;
    case Page::Images:
        if (m_directory.empty()) {
            SetPage(Page::Home);
        } else {
            Browse(m_directory == m_browserRoot ? fs::path{} : m_directory.parent_path());
        }
        break;
    case Page::Slot: SetPage(Page::Slots); break;
    case Page::Slots: SetPage(m_stateAction == StateAction::Manage ? Page::Saves : Page::Game); break;
    case Page::Memory: SetPage(Page::Saves); break;
    case Page::Confirm:
        m_confirm = {};
        SetPage(m_returnPage);
        break;
    case Page::Controls:
        SetPage(m_controlsReturnPage);
        m_selected = std::min(m_controlsReturnSelection, m_rows.empty() ? size_t{0} : m_rows.size() - 1);
        break;
    default: SetPage(m_started ? Page::Game : Page::Home); break;
    }
}

void Frontend::Input(uint32_t held, uint32_t pressed) {
    if (m_listening) {
        if (pressed & ps5::Touchpad) {
            m_listening = false;
            BuildRows();
            return;
        }
        for (unsigned i = 0; i < std::size(kBindings); ++i) {
            if (pressed & kBindings[i].physical) {
                auto &map = m_maps[m_player];
                std::swap(map[m_selected - 1], *std::find(map.begin(), map.end(), i));
                SaveMapping();
                m_audio.PlayMenuSound(ps5::MenuSound::Confirm);
                break;
            }
        }
        return;
    }
    if (pressed & (ps5::Circle | ps5::Touchpad)) {
        if (m_page != Page::Home) {
            m_audio.PlayMenuSound(ps5::MenuSound::Back);
        }
        Back();
        return;
    }
    if (pressed & ps5::Triangle) {
        if (m_page == Page::Controls) {
            m_audio.PlayMenuSound(ps5::MenuSound::Back);
            Back();
        } else if (m_page != Page::Confirm) {
            m_audio.PlayMenuSound(ps5::MenuSound::Confirm);
            m_controlsReturnPage = m_page;
            m_controlsReturnSelection = m_selected;
            SetPage(Page::Controls);
        }
        return;
    }
    if (m_page == Page::Controls) {
        return;
    }
    if (m_page == Page::Home && (pressed & ps5::Square)) {
        m_audio.PlayMenuSound(ps5::MenuSound::Confirm);
        OpenLibrary();
        return;
    }
    const auto now = Clock::now();
    const bool repeatHorizontal = m_page == Page::Images || (m_page == Page::Audio && m_selected < 2);
    const uint32_t directions = ps5::Up | ps5::Down | (repeatHorizontal ? ps5::Left | ps5::Right : 0);
    const uint32_t direction = held & directions;
    if (direction != m_repeatDirection) {
        m_repeatDirection = direction;
        m_nextRepeat = now + 300ms;
    } else if (direction && now >= m_nextRepeat) {
        pressed |= direction;
        m_nextRepeat = now + 90ms;
    }

    if (!m_rows.empty()) {
        const size_t before = m_selected;
        if (m_page == Page::Images) {
            const size_t columns = ps5::kLibraryColumns;
            const size_t last = m_rows.size() - 1;
            const size_t pageSize = ps5::kLibraryPageSize;
            if ((pressed & ps5::Up) && m_selected >= columns) {
                m_selected -= columns;
            } else if ((pressed & ps5::Down) && m_selected / columns < last / columns) {
                m_selected = std::min(m_selected + columns, last);
            } else if ((pressed & ps5::Left) && m_selected % columns != 0) {
                --m_selected;
            } else if ((pressed & ps5::Right) && m_selected % columns + 1 < columns && m_selected < last) {
                ++m_selected;
            } else if ((pressed & ps5::L1) && m_selected >= pageSize) {
                m_selected -= pageSize;
            } else if ((pressed & ps5::R1) && m_selected / pageSize < last / pageSize) {
                m_selected = std::min(m_selected + pageSize, last);
            }
        } else if ((pressed & ps5::Up) && m_selected) {
            --m_selected;
        } else if ((pressed & ps5::Down) && m_selected + 1 < m_rows.size()) {
            ++m_selected;
        } else if (pressed & ps5::L1) {
            m_selected -= std::min(m_selected, ps5::kMenuVisibleRows);
        } else if (pressed & ps5::R1) {
            m_selected = std::min(m_selected + ps5::kMenuVisibleRows, m_rows.size() - 1);
        }
        if (m_selected != before) {
            m_audio.PlayMenuSound(ps5::MenuSound::Navigate);
            m_dirty = true;
        }
    }
    if (pressed & ps5::Cross) {
        Activate();
    } else if ((m_page == Page::Video || m_page == Page::Audio || (m_page == Page::Mapping && m_selected == 0)) &&
               (pressed & (ps5::Left | ps5::Right))) {
        Activate(pressed & ps5::Left ? -1 : 1);
    }
}

int Frontend::Run() {
    if (!m_video.Open(m_settings)) {
        return 1;
    }
    m_pads.Open();
    m_saturn->VDP.UseSoftwareRenderer();
    m_saturn->VDP.SetSoftwareRenderCallback({&m_video, [](uint32 *data, uint32 w, uint32 h, void *context) {
                                                 static_cast<ps5::Video *>(context)->CopyFrame(data, w, h);
                                             }});
    m_audio.SetSettings(m_audioSettings);
    if (m_audio.Open()) {
        m_saturn->SCSP.SetSampleCallback({&m_audio, [](sint16 left, sint16 right, void *context) {
                                              static_cast<ps5::Audio *>(context)->PushSample(left, right);
                                          }});
    }

    auto &port1 = m_saturn->SMPC.GetPeripheralPort1();
    auto &port2 = m_saturn->SMPC.GetPeripheralPort2();
    port1.ConnectControlPad();
    const auto reportPad = [](ymir::peripheral::PeripheralReport &report, void *ctx) {
        report.report.controlPad.buttons = *static_cast<Button *>(ctx);
    };
    port1.SetPeripheralReportCallback({&m_saturnButtons[0], reportPad});
    port2.SetPeripheralReportCallback({&m_saturnButtons[1], reportPad});
    m_saturn->CDBlock.SetGuestTrayOpenCallback({&m_guestOpenedTray, [](void *ctx) {
                                                  *static_cast<bool *>(ctx) = true;
                                              }});
    OpenMenu();
    Status(m_storage.SetupError());

    uint32_t previousButtons = 0;
    auto videoDeadline = Clock::now();
    bool menuPreviouslyOpen = m_menuOpen;
    while (m_running) {
        const auto pads = m_pads.Read();
        const uint32_t buttons = pads[0].buttons;
        const uint32_t pressed = buttons & ~previousButtons;
        constexpr uint32_t gameMenuButtons = ps5::L3 | ps5::R3;
        const bool gameMenuPressed = (buttons & gameMenuButtons) == gameMenuButtons &&
                                     (previousButtons & gameMenuButtons) != gameMenuButtons;
        previousButtons = buttons;

        if (m_menuOpen && !m_usbMount.valid()) {
            if (PollMedia()) {
                const Page activePage = m_page == Page::Confirm ? m_returnPage : m_page;
                if (activePage == Page::Slots || activePage == Page::Slot) {
                    m_confirm = {};
                    SetPage(m_stateAction == StateAction::Manage ? Page::Saves : Page::Game);
                } else if (activePage == Page::Cheats) {
                    SetPage(m_cheats.Entries().empty() ? Page::Game : Page::Cheats);
                } else if (m_page == Page::Game || m_page == Page::Saves) {
                    BuildRows();
                }
            }
            Input(buttons, pressed);
        } else if (!m_menuOpen && (gameMenuPressed || (pressed & ps5::Touchpad))) {
            OpenMenu();
            m_audio.PlayMenuSound(ps5::MenuSound::Back);
        }
        if (!m_running) {
            break;
        }

        const auto now = Clock::now();
        if (m_usbMount.valid()) {
            // The mount worker owns the Saturn core until the reader is ready.
            if (!m_usbFrameShown || m_usbMount.wait_for(0s) != std::future_status::ready) {
                m_menu.DrawDiscLoading(std::chrono::duration<double>(now - m_usbStarted).count());
                if (!m_video.PresentMenu(m_menu.Pixels(), m_settings.frameGen != 0)) {
                    return 1;
                }
                m_usbFrameShown = true;
                std::this_thread::sleep_until(now + 33ms);
                continue;
            }
            const auto error = m_usbMount.get();
            if (!m_video.HasGpu()) {
                BuildRows();
            }
            if (error.empty()) {
                FinishBoot(m_saturn->GetCDInterface().GetDiscHeader().gameTitle);
            } else {
                Status(error);
            }
        }

        if (pads[1].connected != port2.GetPeripheral().IsConnected()) {
            if (pads[1].connected) {
                port2.ConnectControlPad();
            } else {
                port2.DisconnectPeripherals();
            }
        }
        const bool modeChanged = menuPreviouslyOpen != m_menuOpen;
        menuPreviouslyOpen = m_menuOpen;
        const double coreHz = CoreHz();
        const bool interpolate = !m_menuOpen && m_settings.frameGen && m_video.HasGpu();
        const double refresh = m_video.DisplayHz();
        const double presentationHz = (m_menuOpen || interpolate) ? std::max(refresh, 30.0) : coreHz;
        const auto period =
            std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / presentationHz));
        if (modeChanged || now - videoDeadline >= period) {
            videoDeadline = now;
        }

        const bool hadGpu = m_video.HasGpu();
        bool drawable = true;
        if (m_menuOpen) {
            UpdateCovers();
            bool menuRepainted = false;
            if (m_dirty) {
                std::vector<MenuHint> hints;
                if (m_page != Page::Controls && !m_rows.empty()) {
                    const char *label = "Select";
                    if (m_page == Page::Cheats) {
                        label = "Toggle";
                    } else if (m_page == Page::Video || m_page == Page::Audio) {
                        label = "Change";
                    }
                    hints.push_back({MenuIcon::Cross, label});
                }
                if (m_page != Page::Home) {
                    hints.push_back({MenuIcon::Circle, m_page == Page::Game ? "Resume" : "Back"});
                }
                if (m_page == Page::Home) {
                    hints.push_back({MenuIcon::Square, "Game library"});
                }
                if (m_page != Page::Controls && m_page != Page::Confirm) {
                    hints.push_back({MenuIcon::Triangle, "Controls"});
                }
                if (m_page == Page::Controls) {
                    hints.push_back({MenuIcon::None, "L3 + R3 / Touchpad  Game menu"});
                } else {
                    hints.push_back({MenuIcon::DPad, "Navigate"});
                    const size_t visible = m_page == Page::Images ? ps5::kLibraryPageSize : ps5::kMenuVisibleRows;
                    if (m_rows.size() > visible) {
                        hints.push_back({MenuIcon::None, "L1 / R1  Page"});
                    }
                }
                if (m_listening) {
                    hints = {{MenuIcon::None, "Touchpad  Cancel"}};
                }
                const bool biosPresent = m_hasBIOS || !ps5::FindBIOS().empty();
                if (m_page == Page::Images) {
                    std::span<const ps5::CoverImage> covers;
                    const size_t first = m_selected / ps5::kLibraryPageSize * ps5::kLibraryPageSize;
                    if (m_libraryCovers.first == first) {
                        covers = m_libraryCovers.images;
                    }
                    m_menu.DrawLibrary(m_detail, m_rows, m_selected, covers, m_status, biosPresent, hints);
                } else {
                    m_menu.Draw(m_title, m_detail, m_rows, m_selected, m_status, biosPresent, hints,
                                m_page != Page::Controls);
                }
                m_dirty = false;
                menuRepainted = true;
            }
            // The menu is a static 1080p image. Uploading it every frame wastes
            // CPU/GPU bandwidth, so present it when it changes and at a slow
            // heartbeat to recover from compositor/device events.
            if (menuRepainted || !m_menuPresented || now - m_lastMenuPresent >= 1s) {
                drawable = m_video.PresentMenu(m_menu.Pixels(), m_settings.frameGen != 0);
                m_menuPresented = drawable;
                m_lastMenuPresent = now;
            }
        } else {
            if (buttons == 0) {
                m_waitForRelease = false;
            }
            const auto framePeriod =
                std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / coreHz));
            const bool due = now + 1ms >= m_emuDeadline;
            if (due) {
                PollMedia();
                m_cheats.Apply(*m_saturn);
                m_saturnButtons[0] = MapButtons(m_waitForRelease ? 0 : buttons, m_maps[0]);
                m_saturnButtons[1] = MapButtons(pads[1].buttons, m_maps[1]);
                m_saturn->RunFrame();
                UpdateDiscChange();
                m_emuDeadline += framePeriod;
                if (now - m_emuDeadline >= framePeriod) {
                    m_emuDeadline = now + framePeriod;
                }
            }
            drawable = m_video.PresentGame(m_settings, due, coreHz);
        }
        if (!drawable) {
            return 1;
        }
        if (hadGpu && !m_video.HasGpu()) {
            if (m_menuOpen && m_page != Page::Confirm) {
                BuildRows();
                Status("Switched to VideoOut after a Vulkan error.");
            }
        }
        videoDeadline += period;
        std::this_thread::sleep_until(videoDeadline);
    }
    return 0;
}

} // namespace

int main(int, char **) {
    // The shell keeps pic1.dds visible until the title releases its boot splash.
    sceSystemServiceHideSplashScreen();

    // The sandbox hides /dev, including the CAM nodes of a USB optical reader.
    // Ask the console's unlock service before this process starts any thread.
    ps5::UnlockSandbox();
    try {
        return std::make_unique<Frontend>()->Run();
    } catch (const std::exception &) {
        return 1;
    }
}

// The native CRT calls this after main and would otherwise terminate with libc exit().
extern "C" [[noreturn]] void catchReturnFromMain(int) {
    for (;;) {
        sceSystemServiceLoadExec("exit", nullptr);
        std::this_thread::sleep_for(std::chrono::seconds{1});
    }
}
