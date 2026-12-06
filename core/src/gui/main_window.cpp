#include <gui/main_window.h>
#include <gui/gui.h>
#include "imgui.h"
#include <stdio.h>
#include <thread>
#include <complex>
#include <gui/widgets/waterfall.h>
#include <gui/widgets/frequency_select.h>
#include <signal_path/iq_frontend.h>
#include <gui/icons.h>
#include <gui/widgets/bandplan.h>
#include <gui/style.h>
#include <config.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/menus/source.h>
#include <gui/menus/display.h>
#include <gui/menus/bandplan.h>
#include <gui/menus/sink.h>
#include <gui/menus/vfo_color.h>
#include <gui/menus/module_manager.h>
#include <gui/menus/theme.h>
#include <gui/dialogs/credits.h>
#include <filesystem>
#include <signal_path/source.h>
#include <gui/dialogs/loading_screen.h>
#include <gui/colormaps.h>
#include <gui/widgets/snr_meter.h>
#include <gui/tuner.h>
#include <gui/dialogs/remote_receivers.h>
#include <utils/hrfreq.h>

namespace {
    enum {
        QUICK_RAD_CMD_GET_MODE = 0,
        QUICK_RAD_CMD_SET_MODE = 1,
        QUICK_RAD_CMD_SET_BANDWIDTH = 3
    };
}

void MainWindow::init() {
    LoadingScreen::show("Initializing UI");
    gui::waterfall.init();
    gui::waterfall.setRawFFTSize(fftSize);

    credits::init();

    core::configManager.acquire();
    json menuElements = core::configManager.conf["menuElements"];
    std::string modulesDir = core::configManager.conf["modulesDirectory"];
    std::string resourcesDir = core::configManager.conf["resourcesDirectory"];
    core::configManager.release();

    // Assert that directories are absolute
    modulesDir = std::filesystem::absolute(modulesDir).string();
    resourcesDir = std::filesystem::absolute(resourcesDir).string();

    // Load menu elements
    gui::menu.order.clear();
    for (auto& elem : menuElements) {
        if (!elem.contains("name")) {
            flog::error("Menu element is missing name key");
            continue;
        }
        if (!elem["name"].is_string()) {
            flog::error("Menu element name isn't a string");
            continue;
        }
        if (!elem.contains("open")) {
            flog::error("Menu element is missing open key");
            continue;
        }
        if (!elem["open"].is_boolean()) {
            flog::error("Menu element name isn't a string");
            continue;
        }
        Menu::MenuOption_t opt;
        opt.name = elem["name"];
        opt.open = elem["open"];
        gui::menu.order.push_back(opt);
    }

    gui::menu.registerEntry("Remote Receivers", remote_receivers::drawSidebar, NULL);
    gui::menu.registerEntry("Source", sourcemenu::draw, NULL);
    gui::menu.registerEntry("Sinks", sinkmenu::draw, NULL);
    gui::menu.registerEntry("Band Plan", bandplanmenu::draw, NULL);
    gui::menu.registerEntry("Display", displaymenu::draw, NULL);
    gui::menu.registerEntry("Theme", thememenu::draw, NULL);
    gui::menu.registerEntry("VFO Color", vfo_color_menu::draw, NULL);
    gui::menu.registerEntry("Module Manager", module_manager_menu::draw, NULL);

    remote_receivers::init();

    gui::freqSelect.init();

    // Set default values for waterfall in case no source init's it
    gui::waterfall.setBandwidth(8000000);
    gui::waterfall.setViewBandwidth(8000000);

    fft_in = (fftwf_complex*)fftwf_malloc(sizeof(fftwf_complex) * fftSize);
    fft_out = (fftwf_complex*)fftwf_malloc(sizeof(fftwf_complex) * fftSize);
    fftwPlan = fftwf_plan_dft_1d(fftSize, fft_in, fft_out, FFTW_FORWARD, FFTW_ESTIMATE);

    sigpath::iqFrontEnd.init(&dummyStream, 8000000, true, 1, false, 1024, 20.0, IQFrontEnd::FFTWindow::NUTTALL, acquireFFTBuffer, releaseFFTBuffer, this);
    sigpath::iqFrontEnd.start();

    vfoCreatedHandler.handler = vfoAddedHandler;
    vfoCreatedHandler.ctx = this;
    sigpath::vfoManager.onVfoCreated.bindHandler(&vfoCreatedHandler);

    flog::info("Loading modules");

    // Load modules from /module directory
    if (std::filesystem::is_directory(modulesDir)) {
        for (const auto& file : std::filesystem::directory_iterator(modulesDir)) {
            std::string path = file.path().generic_string();
            if (file.path().extension().generic_string() != SDRPP_MOD_EXTENTSION) {
                continue;
            }
            if (!file.is_regular_file()) { continue; }
            flog::info("Loading {0}", path);
            LoadingScreen::show("Loading " + file.path().filename().string());
            core::moduleManager.loadModule(path);
        }
    }
    else {
        flog::warn("Module directory {0} does not exist, not loading modules from directory", modulesDir);
    }

    // Read module config
    core::configManager.acquire();
    std::vector<std::string> modules = core::configManager.conf["modules"];
    auto modList = core::configManager.conf["moduleInstances"].items();
    core::configManager.release();

    // Load additional modules specified through config
    for (auto const& path : modules) {
#ifndef __ANDROID__
        std::string apath = std::filesystem::absolute(path).string();
        flog::info("Loading {0}", apath);
        LoadingScreen::show("Loading " + std::filesystem::path(path).filename().string());
        core::moduleManager.loadModule(apath);
#else
        core::moduleManager.loadModule(path);
#endif
    }

    // Create module instances
    for (auto const& [name, _module] : modList) {
        std::string mod = _module["module"];
        bool enabled = _module["enabled"];
        flog::info("Initializing {0} ({1})", name, mod);
        LoadingScreen::show("Initializing " + name + " (" + mod + ")");
        core::moduleManager.createInstance(name, mod);
        if (!enabled) { core::moduleManager.disableInstance(name); }
    }

    // Load color maps
    LoadingScreen::show("Loading color maps");
    flog::info("Loading color maps");
    if (std::filesystem::is_directory(resourcesDir + "/colormaps")) {
        for (const auto& file : std::filesystem::directory_iterator(resourcesDir + "/colormaps")) {
            std::string path = file.path().generic_string();
            LoadingScreen::show("Loading " + file.path().filename().string());
            flog::info("Loading {0}", path);
            if (file.path().extension().generic_string() != ".json") {
                continue;
            }
            if (!file.is_regular_file()) { continue; }
            colormaps::loadMap(path);
        }
    }
    else {
        flog::warn("Color map directory {0} does not exist, not loading modules from directory", modulesDir);
    }

    gui::waterfall.updatePalletteFromArray(colormaps::maps["Turbo"].map, colormaps::maps["Turbo"].entryCount);

    sourcemenu::init();
    sinkmenu::init();
    bandplanmenu::init();
    displaymenu::init();
    vfo_color_menu::init();
    module_manager_menu::init();

    // TODO for 0.2.5
    // Fix gain not updated on startup, soapysdr

    // Update UI settings
    LoadingScreen::show("Loading configuration");
    core::configManager.acquire();
    fftMin = core::configManager.conf["min"];
    fftMax = core::configManager.conf["max"];
    gui::waterfall.setFFTMin(fftMin);
    gui::waterfall.setWaterfallMin(fftMin);
    gui::waterfall.setFFTMax(fftMax);
    gui::waterfall.setWaterfallMax(fftMax);

    double frequency = core::configManager.conf["frequency"];

    showMenu = core::configManager.conf["showMenu"];
    startedWithMenuClosed = !showMenu;

    gui::freqSelect.setFrequency(frequency);
    gui::freqSelect.frequencyChanged = false;
    sigpath::sourceManager.tune(frequency);
    gui::waterfall.setCenterFrequency(frequency);
    bw = 1.0;
    gui::waterfall.vfoFreqChanged = false;
    gui::waterfall.centerFreqMoved = false;
    gui::waterfall.selectFirstVFO();

    menuWidth = core::configManager.conf["menuWidth"];
    newWidth = menuWidth;

    fftHeight = core::configManager.conf["fftHeight"];
    gui::waterfall.setFFTHeight(fftHeight);

    tuningMode = core::configManager.conf["centerTuning"] ? tuner::TUNER_MODE_CENTER : tuner::TUNER_MODE_NORMAL;
    gui::waterfall.VFOMoveSingleClick = (tuningMode == tuner::TUNER_MODE_CENTER);

    simpleMode = core::configManager.conf.value("simpleMode", true);
    gui::menu.simpleMode = simpleMode;
    sourcemenu::setSimpleMode(simpleMode);

    core::configManager.release();

    // Correct the offset of all VFOs so that they fit on the screen
    float finalBwHalf = gui::waterfall.getBandwidth() / 2.0;
    for (auto& [_name, _vfo] : gui::waterfall.vfos) {
        if (_vfo->lowerOffset < -finalBwHalf) {
            sigpath::vfoManager.setCenterOffset(_name, (_vfo->bandwidth / 2) - finalBwHalf);
            continue;
        }
        if (_vfo->upperOffset > finalBwHalf) {
            sigpath::vfoManager.setCenterOffset(_name, finalBwHalf - (_vfo->bandwidth / 2));
            continue;
        }
    }

    autostart = core::args["autostart"].b();
    initComplete = true;

    core::moduleManager.doPostInitAll();
}

float* MainWindow::acquireFFTBuffer(void* ctx) {
    return gui::waterfall.getFFTBuffer();
}

void MainWindow::releaseFFTBuffer(void* ctx) {
    gui::waterfall.pushFFT();
}

void MainWindow::vfoAddedHandler(VFOManager::VFO* vfo, void* ctx) {
    MainWindow* _this = (MainWindow*)ctx;
    std::string name = vfo->getName();
    core::configManager.acquire();
    if (!core::configManager.conf["vfoOffsets"].contains(name)) {
        core::configManager.release();
        return;
    }
    double offset = core::configManager.conf["vfoOffsets"][name];
    core::configManager.release();

    double viewBW = gui::waterfall.getViewBandwidth();
    double viewOffset = gui::waterfall.getViewOffset();

    double viewLower = viewOffset - (viewBW / 2.0);
    double viewUpper = viewOffset + (viewBW / 2.0);

    double newOffset = std::clamp<double>(offset, viewLower, viewUpper);

    sigpath::vfoManager.setCenterOffset(name, _this->initComplete ? newOffset : offset);
}

void MainWindow::tunePreset(double freq, int radioMode, float radioBw) {
    tuner::tune(tuningMode, gui::waterfall.selectedVFO, freq);
    gui::freqSelect.setFrequency(freq);
    gui::freqSelect.frequencyChanged = false;
    if (core::modComManager.interfaceExists("Radio")) {
        core::modComManager.callInterface("Radio", QUICK_RAD_CMD_SET_MODE, &radioMode, NULL);
        core::modComManager.callInterface("Radio", QUICK_RAD_CMD_SET_BANDWIDTH, &radioBw, NULL);
    }
    core::configManager.acquire();
    core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
    if (gui::waterfall.selectedVFO != "" && gui::waterfall.vfos.find(gui::waterfall.selectedVFO) != gui::waterfall.vfos.end()) {
        core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = gui::waterfall.vfos[gui::waterfall.selectedVFO]->generalOffset;
    }
    core::configManager.release(true);
}

void MainWindow::draw() {
    remote_receivers::update();
    ImGui::Begin("Main", NULL, WINDOW_FLAGS);
    ImVec4 textCol = ImGui::GetStyleColorVec4(ImGuiCol_Text);

    ImGui::WaterfallVFO* vfo = NULL;
    if (gui::waterfall.selectedVFO != "") {
        vfo = gui::waterfall.vfos[gui::waterfall.selectedVFO];
    }

    // Handle VFO movement
    if (vfo != NULL) {
        if (vfo->centerOffsetChanged) {
            if (tuningMode == tuner::TUNER_MODE_CENTER) {
                tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, gui::waterfall.getCenterFrequency() + vfo->generalOffset);
            }
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency() + vfo->generalOffset);
            gui::freqSelect.frequencyChanged = false;
            core::configManager.acquire();
            core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
            core::configManager.release(true);
        }
    }

    sigpath::vfoManager.updateFromWaterfall(&gui::waterfall);

    // Handle selection of another VFO
    if (gui::waterfall.selectedVFOChanged) {
        gui::freqSelect.setFrequency((vfo != NULL) ? (vfo->generalOffset + gui::waterfall.getCenterFrequency()) : gui::waterfall.getCenterFrequency());
        gui::waterfall.selectedVFOChanged = false;
        gui::freqSelect.frequencyChanged = false;
    }

    // Handle change in selected frequency
    if (gui::freqSelect.frequencyChanged) {
        gui::freqSelect.frequencyChanged = false;
        tuner::tune(tuningMode, gui::waterfall.selectedVFO, gui::freqSelect.frequency);
        if (vfo != NULL) {
            vfo->centerOffsetChanged = false;
            vfo->lowerOffsetChanged = false;
            vfo->upperOffsetChanged = false;
        }
        core::configManager.acquire();
        core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
        if (vfo != NULL) {
            core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
        }
        core::configManager.release(true);
    }

    // Handle dragging the frequency scale
    if (gui::waterfall.centerFreqMoved) {
        gui::waterfall.centerFreqMoved = false;
        sigpath::sourceManager.tune(gui::waterfall.getCenterFrequency());
        if (vfo != NULL) {
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency() + vfo->generalOffset);
        }
        else {
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency());
        }
        core::configManager.acquire();
        core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
        core::configManager.release(true);
    }

    int _fftHeight = gui::waterfall.getFFTHeight();
    if (fftHeight != _fftHeight) {
        fftHeight = _fftHeight;
        core::configManager.acquire();
        core::configManager.conf["fftHeight"] = fftHeight;
        core::configManager.release(true);
    }

    // Top Bar
    ImVec2 btnSize(28 * style::uiScale, 28 * style::uiScale);
    float pillHeight = 36.0f * style::uiScale;
    ImGui::PushID(ImGui::GetID("sdrpp_menu_btn"));
    if (ImGui::ImageButton(icons::MENU, btnSize, ImVec2(0, 0), ImVec2(1, 1), 4, ImVec4(0, 0, 0, 0), textCol) || ImGui::IsKeyPressed(ImGuiKey_Menu, false)) {
        showMenu = !showMenu;
        core::configManager.acquire();
        core::configManager.conf["showMenu"] = showMenu;
        core::configManager.release(true);
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Toggle Sidebar"); }
    ImGui::PopID();

    ImGui::SameLine();

    bool tmpPlaySate = playing;
    if (playButtonLocked && !tmpPlaySate) { style::beginDisabled(); }
    if (playing) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.26f, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.94f, 0.28f, 0.32f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.75f, 0.16f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Stop##sdrpp_stop_btn", ImVec2(76.0f * style::uiScale, pillHeight)) || ImGui::IsKeyPressed(ImGuiKey_End, false)) {
            setPlayState(false);
        }
        ImGui::PopStyleColor(4);
    }
    else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.06f, 0.72f, 0.50f, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.80f, 0.56f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.04f, 0.58f, 0.40f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Listen##sdrpp_play_btn", ImVec2(76.0f * style::uiScale, pillHeight)) || ImGui::IsKeyPressed(ImGuiKey_End, false)) {
            setPlayState(true);
        }
        ImGui::PopStyleColor(4);
    }
    if (playButtonLocked && !tmpPlaySate) {
        style::endDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Connect to a remote receiver or select a source first");
        }
    }

    // Handle auto-start
    if (autostart) {
        autostart = false;
        setPlayState(true);
    }

    ImGui::SameLine();
    float origY = ImGui::GetCursorPosY();

    sigpath::sinkManager.showVolumeSlider(gui::waterfall.selectedVFO, "##_sdrpp_main_volume_", 175 * style::uiScale, btnSize.x, 4, true);

    ImGui::SameLine();

    ImGui::SetCursorPosY(origY);
    gui::freqSelect.draw();

    ImGui::SameLine();
    ImGui::SetCursorPosY(origY + (4.0f * style::uiScale));
    if (ImGui::Button("Tune##_quick_tune_btn", ImVec2(52.0f * style::uiScale, 28.0f * style::uiScale)) ||
        (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Slash, false))) {
        showQuickTune = true;
        snprintf(quickTuneBuf, sizeof(quickTuneBuf), "%.6fM", gui::freqSelect.frequency / 1e6);
        ImGui::OpenPopup("Quick Tune##sdrpp_quick_tune_popup");
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Type a frequency (e.g. 98.5M, 7.074M, 145.5M)"); }

    if (ImGui::BeginPopup("Quick Tune##sdrpp_quick_tune_popup")) {
        ImGui::TextDisabled("Enter frequency (Hz, k, M, G):");
        if (ImGui::IsWindowAppearing()) { ImGui::SetKeyboardFocusHere(); }
        bool submit = ImGui::InputText("##quick_tune_input", quickTuneBuf, sizeof(quickTuneBuf), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Go") || submit) {
            double parsed = 0.0;
            if (hrfreq::fromString(quickTuneBuf, parsed) && parsed > 0.0) {
                tuner::tune(tuningMode, gui::waterfall.selectedVFO, parsed);
                gui::freqSelect.setFrequency(parsed);
                gui::freqSelect.frequencyChanged = false;
                core::configManager.acquire();
                core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
                core::configManager.release(true);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::SameLine();

    ImGui::SetCursorPosY(origY);
    if (tuningMode == tuner::TUNER_MODE_CENTER) {
        ImGui::PushID(ImGui::GetID("sdrpp_ena_st_btn"));
        if (ImGui::ImageButton(icons::CENTER_TUNING, btnSize, ImVec2(0, 0), ImVec2(1, 1), 4, ImVec4(0, 0, 0, 0), textCol)) {
            tuningMode = tuner::TUNER_MODE_NORMAL;
            gui::waterfall.VFOMoveSingleClick = false;
            core::configManager.acquire();
            core::configManager.conf["centerTuning"] = false;
            core::configManager.release(true);
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Center Tuning (click to switch to Free Tuning)"); }
        ImGui::PopID();
    }
    else {
        ImGui::PushID(ImGui::GetID("sdrpp_dis_st_btn"));
        if (ImGui::ImageButton(icons::NORMAL_TUNING, btnSize, ImVec2(0, 0), ImVec2(1, 1), 4, ImVec4(0, 0, 0, 0), textCol)) {
            tuningMode = tuner::TUNER_MODE_CENTER;
            gui::waterfall.VFOMoveSingleClick = true;
            tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, gui::freqSelect.frequency);
            core::configManager.acquire();
            core::configManager.conf["centerTuning"] = true;
            core::configManager.release(true);
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Free Tuning (click to switch to Center Tuning)"); }
        ImGui::PopID();
    }

    ImGui::SameLine();
    ImGui::SetCursorPosY(origY + (4.0f * style::uiScale));
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button("Remote##_top_remote_btn", ImVec2(76.0f * style::uiScale, 28.0f * style::uiScale))) {
        remote_receivers::openModal();
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Browse & connect to live remote receivers worldwide"); }

    ImGui::SameLine();
    ImGui::SetCursorPosY(origY + (4.0f * style::uiScale));
    if (ImGui::Button(simpleMode ? "Simple##_mode_toggle" : "Pro##_mode_toggle", ImVec2(62.0f * style::uiScale, 28.0f * style::uiScale))) {
        simpleMode = !simpleMode;
        gui::menu.simpleMode = simpleMode;
        sourcemenu::setSimpleMode(simpleMode);
        core::configManager.acquire();
        core::configManager.conf["simpleMode"] = simpleMode;
        core::configManager.release(true);
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip(simpleMode ? "Simple Mode (click for full Pro controls)" : "Pro Mode (click for simplified UI)"); }

    ImGui::SameLine();

    int snrOffset = 58.0f * style::uiScale;
    int snrWidth = std::clamp<int>(ImGui::GetWindowSize().x - ImGui::GetCursorPosX() - snrOffset, 90.0f * style::uiScale, 200.0f * style::uiScale);
    int snrPos = std::max<int>(ImGui::GetWindowSize().x - (snrWidth + snrOffset), ImGui::GetCursorPosX());

    ImGui::SetCursorPosX(snrPos);
    ImGui::SetCursorPosY(origY + (5.0f * style::uiScale));
    ImGui::SetNextItemWidth(snrWidth);
    ImGui::SNRMeter((vfo != NULL) ? gui::waterfall.selectedVFOSNR : 0);

    // Note: this is what makes the vertical size correct, needs to be fixed
    ImGui::SameLine();

    // Logo button
    ImGui::SetCursorPosX(ImGui::GetWindowSize().x - (44 * style::uiScale));
    ImGui::SetCursorPosY(10.0f * style::uiScale);
    if (ImGui::ImageButton(icons::LOGO, ImVec2(30 * style::uiScale, 30 * style::uiScale), ImVec2(0, 0), ImVec2(1, 1), 0)) {
        showCredits = true;
    }
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        showCredits = false;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        showCredits = false;
    }

    // Quick Mode & Band Presets Strip
    ImGui::SetCursorPosY(52.0f * style::uiScale);
    ImGui::BeginChild("QuickStrip", ImVec2(0, 30.0f * style::uiScale), false, ImGuiWindowFlags_NoScrollbar);
    {
        int currentMode = -1;
        if (core::modComManager.interfaceExists("Radio")) {
            core::modComManager.callInterface("Radio", QUICK_RAD_CMD_GET_MODE, NULL, &currentMode);
        }
        struct ModeDef { const char* label; int id; float bw; };
        const ModeDef modes[] = {
            { "WFM", 1, 180000.0f },
            { "NFM", 0, 12500.0f },
            { "AM",  2, 9000.0f },
            { "USB", 4, 2700.0f },
            { "LSB", 6, 2700.0f },
            { "CW",  5, 500.0f }
        };
        for (int m = 0; m < 6; m++) {
            bool active = (currentMode == modes[m].id);
            if (active) { ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)); }
            if (ImGui::Button(modes[m].label)) {
                if (core::modComManager.interfaceExists("Radio")) {
                    int mid = modes[m].id;
                    float mbw = modes[m].bw;
                    core::modComManager.callInterface("Radio", QUICK_RAD_CMD_SET_MODE, &mid, NULL);
                    core::modComManager.callInterface("Radio", QUICK_RAD_CMD_SET_BANDWIDTH, &mbw, NULL);
                }
            }
            if (active) { ImGui::PopStyleColor(); }
            ImGui::SameLine();
        }

        ImGui::TextDisabled("|");
        ImGui::SameLine();

        struct PresetDef { const char* label; double freq; int mode; float bw; };
        const PresetDef presets[] = {
            { "FM 98.5M",    98500000.0,  1, 180000.0f },
            { "Air 121.5M",  121500000.0, 2, 10000.0f },
            { "WX 162.55M",  162550000.0, 0, 12500.0f },
            { "2m 145.5M",   145500000.0, 0, 12500.0f },
            { "40m 7.074M",  7074000.0,   6, 2700.0f },
            { "20m 14.20M",  14200000.0,  4, 2700.0f },
            { "WWV 10M",     10000000.0,  2, 9000.0f },
            { "SW 9.50M",    9500000.0,   2, 9000.0f }
        };
        for (int p = 0; p < 8; p++) {
            if (ImGui::Button(presets[p].label)) {
                tunePreset(presets[p].freq, presets[p].mode, presets[p].bw);
            }
            if (p < 7) { ImGui::SameLine(); }
        }

        std::string rLabel, rErr;
        bool rConn = false, rConnIng = false;
        double rMin = 0.0, rMax = 0.0;
        if (remote_receivers::getActiveRemoteStatus(rLabel, rConn, rConnIng, rErr, rMin, rMax)) {
            std::string badge = rConnIng ? "Connecting..." : (rConn ? ("Live: " + rLabel) : (!rErr.empty() ? rErr : "Remote idle"));
            float badgeW = ImGui::CalcTextSize(badge.c_str()).x + 14.0f * style::uiScale;
            float availX = ImGui::GetWindowContentRegionMax().x;
            if (ImGui::GetCursorPosX() + badgeW + 16.0f < availX) {
                ImGui::SameLine();
                ImGui::SetCursorPosX(availX - badgeW);
                if (rConnIng) ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "%s", badge.c_str());
                else if (rConn) ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "%s", badge.c_str());
                else if (!rErr.empty()) ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.40f, 1.0f), "%s", badge.c_str());
                else ImGui::TextDisabled("%s", badge.c_str());
            }
        }
    }
    ImGui::EndChild();

    // Reset waterfall lock
    lockWaterfallControls = showCredits || remote_receivers::isModalOpen();

    // Handle menu resize
    ImVec2 winSize = ImGui::GetWindowSize();
    ImVec2 mousePos = ImGui::GetMousePos();
    if (!lockWaterfallControls && showMenu) {
        float curY = ImGui::GetCursorPosY();
        bool click = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (grabbingMenu) {
            newWidth = mousePos.x;
            newWidth = std::clamp<float>(newWidth, 250, winSize.x - 250);
            ImGui::GetForegroundDrawList()->AddLine(ImVec2(newWidth, curY), ImVec2(newWidth, winSize.y - 10), ImGui::GetColorU32(ImGuiCol_SeparatorActive));
        }
        if (mousePos.x >= newWidth - (2.0f * style::uiScale) && mousePos.x <= newWidth + (2.0f * style::uiScale) && mousePos.y > curY) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            if (click) {
                grabbingMenu = true;
            }
        }
        else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        }
        if (!down && grabbingMenu) {
            grabbingMenu = false;
            menuWidth = newWidth;
            core::configManager.acquire();
            core::configManager.conf["menuWidth"] = menuWidth;
            core::configManager.release(true);
        }
    }

    // Process menu keybinds
    displaymenu::checkKeybinds();

    // Left Column
    if (showMenu) {
        ImGui::Columns(3, "WindowColumns", false);
        ImGui::SetColumnWidth(0, menuWidth);
        ImGui::SetColumnWidth(1, std::max<int>(winSize.x - menuWidth - (60.0f * style::uiScale), 100.0f * style::uiScale));
        ImGui::SetColumnWidth(2, 60.0f * style::uiScale);
        ImGui::BeginChild("Left Column");

        if (gui::menu.draw(firstMenuRender)) {
            core::configManager.acquire();
            json arr = json::array();
            for (int i = 0; i < gui::menu.order.size(); i++) {
                arr[i]["name"] = gui::menu.order[i].name;
                arr[i]["open"] = gui::menu.order[i].open;
            }
            core::configManager.conf["menuElements"] = arr;

            // Update enabled and disabled modules
            for (auto [_name, inst] : core::moduleManager.instances) {
                if (!core::configManager.conf["moduleInstances"].contains(_name)) { continue; }
                core::configManager.conf["moduleInstances"][_name]["enabled"] = inst.instance->isEnabled();
            }

            core::configManager.release(true);
        }
        if (startedWithMenuClosed) {
            startedWithMenuClosed = false;
        }
        else {
            firstMenuRender = false;
        }

        if (!simpleMode && ImGui::CollapsingHeader("Debug")) {
            ImGui::Text("Frame time: %.3f ms/frame", ImGui::GetIO().DeltaTime * 1000.0f);
            ImGui::Text("Framerate: %.1f FPS", ImGui::GetIO().Framerate);
            ImGui::Text("Center Frequency: %.0f Hz", gui::waterfall.getCenterFrequency());
            ImGui::Text("Source name: %s", sourceName.c_str());
            ImGui::Checkbox("Show demo window", &demoWindow);
            ImGui::Text("ImGui version: %s", ImGui::GetVersion());

            // ImGui::Checkbox("Bypass buffering", &sigpath::iqFrontEnd.inputBuffer.bypass);

            // ImGui::Text("Buffering: %d", (sigpath::iqFrontEnd.inputBuffer.writeCur - sigpath::iqFrontEnd.inputBuffer.readCur + 32) % 32);

            if (ImGui::Button("Test Bug")) {
                flog::error("Will this make the software crash?");
            }

            if (ImGui::Button("Testing something")) {
                gui::menu.order[0].open = true;
                firstMenuRender = true;
            }

            ImGui::Checkbox("WF Single Click", &gui::waterfall.VFOMoveSingleClick);
            ImGui::Checkbox("Lock Menu Order", &gui::menu.locked);

            ImGui::Spacing();
        }

        ImGui::EndChild();
    }
    else {
        // When hiding the menu bar
        ImGui::Columns(3, "WindowColumns", false);
        ImGui::SetColumnWidth(0, 8 * style::uiScale);
        ImGui::SetColumnWidth(1, winSize.x - ((8 + 60) * style::uiScale));
        ImGui::SetColumnWidth(2, 60.0f * style::uiScale);
    }

    // Right Column
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::NextColumn();
    ImGui::PopStyleVar();

    ImGui::BeginChild("Waterfall");

    gui::waterfall.draw();

    // Welcome or connection status overlay when idle
    if (!playing && !remote_receivers::isModalOpen()) {
        std::string rLabel, rErr;
        bool rConn = false, rConnIng = false;
        double rMin = 0.0, rMax = 0.0;
        bool isRemote = remote_receivers::getActiveRemoteStatus(rLabel, rConn, rConnIng, rErr, rMin, rMax);

        ImVec2 wfPos = ImGui::GetWindowPos();
        ImVec2 wfSz = ImGui::GetWindowSize();
        if (isRemote && (rConnIng || !rErr.empty())) {
            float barW = std::min(520.0f * style::uiScale, wfSz.x - 40.0f);
            float barH = 44.0f * style::uiScale;
            ImGui::SetNextWindowPos(ImVec2(wfPos.x + (wfSz.x - barW) * 0.5f, wfPos.y + 18.0f * style::uiScale), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(barW, barH), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_PopupBg));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * style::uiScale);
            ImGui::BeginChild("##RemoteToast", ImVec2(barW, barH), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::SetCursorPosY(11.0f * style::uiScale);
            ImGui::SetCursorPosX(14.0f * style::uiScale);
            if (rConnIng) {
                ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "Connecting to remote receiver...");
            }
            else {
                ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.40f, 1.0f), "%s", rErr.c_str());
                ImGui::SameLine();
                ImGui::SetCursorPosX(barW - 134.0f * style::uiScale);
                ImGui::SetCursorPosY(8.0f * style::uiScale);
                if (ImGui::Button("Pick Another", ImVec2(120.0f * style::uiScale, 26.0f * style::uiScale))) {
                    remote_receivers::openModal();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        }
        else if (!hasPlayedOnce && !welcomeDismissed && wfSz.x > 360.0f * style::uiScale && wfSz.y > 220.0f * style::uiScale) {
            float cardW = std::min(430.0f * style::uiScale, wfSz.x - 40.0f);
            float cardH = 190.0f * style::uiScale;
            ImVec2 cardPos(wfPos.x + (wfSz.x - cardW) * 0.5f, wfPos.y + (wfSz.y - cardH) * 0.5f);
            ImGui::SetNextWindowPos(cardPos, ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(cardW, cardH), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_PopupBg));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f * style::uiScale);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::BeginChild("##WelcomeCard", ImVec2(cardW, cardH), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::SetCursorPos(ImVec2(18.0f * style::uiScale, 16.0f * style::uiScale));
            ImGui::BeginGroup();
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "Welcome to SDR++");
            ImGui::Spacing();
            ImGui::PushTextWrapPos(cardW - 36.0f * style::uiScale);
            ImGui::TextDisabled("No SDR hardware plugged in? Listen to live public receivers worldwide (HF, FM, Airband, Ham) with zero hardware.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            ImGui::Spacing();

            float innerW = cardW - 36.0f * style::uiScale;
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if (ImGui::Button("Browse Live Remote Receivers", ImVec2(innerW, 34.0f * style::uiScale))) {
                remote_receivers::openModal();
            }
            ImGui::PopStyleColor();

            float halfBtn = (innerW - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (ImGui::Button("Quick VHF / FM", ImVec2(halfBtn, 28.0f * style::uiScale))) {
                remote_receivers::quickConnectBest(remote_receivers::RECEIVER_SPYSERVER);
            }
            ImGui::SameLine();
            if (ImGui::Button("Quick HF 0-30 MHz", ImVec2(halfBtn, 28.0f * style::uiScale))) {
                remote_receivers::quickConnectBest(remote_receivers::RECEIVER_KIWISDR);
            }

            ImGui::Spacing();
            if (ImGui::SmallButton("Dismiss")) {
                welcomeDismissed = true;
            }
            ImGui::EndGroup();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
        }
    }

    ImGui::EndChild();

    if (!lockWaterfallControls) {
        // Handle arrow keys
        if (vfo != NULL && (gui::waterfall.mouseInFFT || gui::waterfall.mouseInWaterfall)) {
            bool freqChanged = false;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) && !gui::freqSelect.digitHovered) {
                double nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset - vfo->snapInterval;
                nfreq = roundl(nfreq / vfo->snapInterval) * vfo->snapInterval;
                tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
                freqChanged = true;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) && !gui::freqSelect.digitHovered) {
                double nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset + vfo->snapInterval;
                nfreq = roundl(nfreq / vfo->snapInterval) * vfo->snapInterval;
                tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
                freqChanged = true;
            }
            if (freqChanged) {
                core::configManager.acquire();
                core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
                if (vfo != NULL) {
                    core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
                }
                core::configManager.release(true);
            }
        }

        // Handle scrollwheel
        int wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0 && (gui::waterfall.mouseInFFT || gui::waterfall.mouseInWaterfall)) {
            double nfreq;
            if (vfo != NULL) {
                // Select factor depending on modifier keys
                double interval;
                if (ImGui::IsKeyDown(ImGuiKey_LeftShift)) {
                    interval = vfo->snapInterval * 10.0;
                }
                else if (ImGui::IsKeyDown(ImGuiKey_LeftAlt)) {
                    interval = vfo->snapInterval * 0.1;
                }
                else {
                    interval = vfo->snapInterval;
                }

                nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset + (interval * wheel);
                nfreq = roundl(nfreq / interval) * interval;
            }
            else {
                nfreq = gui::waterfall.getCenterFrequency() - (gui::waterfall.getViewBandwidth() * wheel / 20.0);
            }
            tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
            gui::freqSelect.setFrequency(nfreq);
            core::configManager.acquire();
            core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
            if (vfo != NULL) {
                core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
            }
            core::configManager.release(true);
        }
    }

    ImGui::NextColumn();
    ImGui::BeginChild("WaterfallControls");

    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - (24.0f * style::uiScale));
    if (ImGui::Button("Auto##_wf_auto_rng", ImVec2(48.0f * style::uiScale, 0))) {
        gui::waterfall.autoRange();
        float nMin = std::clamp(gui::waterfall.getFFTMin(), -160.0f, -10.0f);
        float nMax = std::clamp(gui::waterfall.getFFTMax(), nMin + 10.0f, 0.0f);
        if (std::isfinite(nMin) && std::isfinite(nMax)) {
            fftMin = nMin;
            fftMax = nMax;
            core::configManager.acquire();
            core::configManager.conf["min"] = fftMin;
            core::configManager.conf["max"] = fftMax;
            core::configManager.release(true);
        }
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Auto-fit spectrum Min/Max levels"); }
    ImGui::Spacing();

    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - (ImGui::CalcTextSize("Zoom").x / 2.0));
    ImGui::TextUnformatted("Zoom");
    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - 10 * style::uiScale);
    ImVec2 wfSliderSize(20.0 * style::uiScale, 125.0 * style::uiScale);
    if (ImGui::VSliderFloat("##_7_", wfSliderSize, &bw, 1.0, 0.0, "")) {
        double factor = (double)bw * (double)bw;

        // Map 0.0 -> 1.0 to 1000.0 -> bandwidth
        double wfBw = gui::waterfall.getBandwidth();
        double delta = wfBw - 1000.0;
        double finalBw = std::min<double>(1000.0 + (factor * delta), wfBw);

        gui::waterfall.setViewBandwidth(finalBw);
        if (vfo != NULL) {
            gui::waterfall.setViewOffset(vfo->centerOffset); // center vfo on screen
        }
    }

    ImGui::NewLine();

    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - (ImGui::CalcTextSize("Max").x / 2.0));
    ImGui::TextUnformatted("Max");
    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - 10 * style::uiScale);
    if (ImGui::VSliderFloat("##_8_", wfSliderSize, &fftMax, 0.0, -160.0f, "")) {
        fftMax = std::max<float>(fftMax, fftMin + 10);
        core::configManager.acquire();
        core::configManager.conf["max"] = fftMax;
        core::configManager.release(true);
    }

    ImGui::NewLine();

    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - (ImGui::CalcTextSize("Min").x / 2.0));
    ImGui::TextUnformatted("Min");
    ImGui::SetCursorPosX((ImGui::GetWindowSize().x / 2.0) - 10 * style::uiScale);
    ImGui::SetItemUsingMouseWheel();
    if (ImGui::VSliderFloat("##_9_", wfSliderSize, &fftMin, 0.0, -160.0f, "")) {
        fftMin = std::min<float>(fftMax - 10, fftMin);
        core::configManager.acquire();
        core::configManager.conf["min"] = fftMin;
        core::configManager.release(true);
    }

    ImGui::EndChild();

    gui::waterfall.setFFTMin(fftMin);
    gui::waterfall.setFFTMax(fftMax);
    gui::waterfall.setWaterfallMin(fftMin);
    gui::waterfall.setWaterfallMax(fftMax);

    ImGui::End();

    remote_receivers::drawModal();

    if (showCredits) {
        credits::show();
    }

    if (demoWindow) {
        ImGui::ShowDemoWindow();
    }
}

void MainWindow::setPlayState(bool _playing) {
    if (_playing == playing) { return; }
    if (_playing) {
        sigpath::iqFrontEnd.flushInputBuffer();
        sigpath::sourceManager.start();
        sigpath::sourceManager.tune(gui::waterfall.getCenterFrequency());
        playing = true;
        hasPlayedOnce = true;
        onPlayStateChange.emit(true);
    }
    else {
        playing = false;
        onPlayStateChange.emit(false);
        sigpath::sourceManager.stop();
        sigpath::iqFrontEnd.flushInputBuffer();
    }
}

void MainWindow::setViewBandwidthSlider(float bandwidth) {
    bw = bandwidth;
}

bool MainWindow::sdrIsRunning() {
    return playing;
}

bool MainWindow::isPlaying() {
    return playing;
}

void MainWindow::setFirstMenuRender() {
    firstMenuRender = true;
}