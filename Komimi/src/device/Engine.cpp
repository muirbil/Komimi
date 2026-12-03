#include <chrono>
#include "device/Engine.h"
#include "device/BluetoothAudio.h"
#include "app/Log.h"

using namespace std::chrono_literals;
using BudsConstants::Xiaomi::Buds6Lite::AncModes;
using winrt::Windows::Devices::Bluetooth::BluetoothConnectionStatus;
using winrt::Windows::Devices::Bluetooth::BluetoothDevice;
using winrt::Windows::Devices::Radios::Radio;
using winrt::Windows::Devices::Radios::RadioAccessStatus;
using winrt::Windows::Devices::Radios::RadioKind;
using winrt::Windows::Devices::Radios::RadioState;

namespace {
    // If the earbuds do not answer a mode change within this time, treat it as failed
    constexpr auto kAncResponseTimeout = 3s;
    // Windows reports the connection before the earbuds are ready to accept RFCOMM
    constexpr auto kAutoConnectDelay = 1500ms;
    // Failed automatic attempts are repeated after 1.5, 3, 6, 12, 24 and 30 s, then the engine
    // waits for the next change reported by Windows
    constexpr int kMaxRetries = 6;
    constexpr std::chrono::milliseconds kMaxRetryDelay = 30s;
    // A freshly turned on adapter needs a moment before it can open connections
    constexpr auto kBluetoothStartDelay = 2s;
    // An open socket does not mean the earbuds answer: Connected only after the reply to GetTargetInfo
    constexpr auto kFirstReplyTimeout = 3s;
    // GetTargetInfo every 30 s; the channel counts as lost after 2 unanswered in a row, because
    // a single one can go unanswered during a call or while the earbuds hand over the lead
    constexpr auto kKeepaliveInterval = 30s;
    constexpr int kKeepaliveMaxMissed = 2;

    // nullptr if there is no Bluetooth adapter (or the Bluetooth service is not running)
    winrt::Windows::Foundation::IAsyncOperation<Radio> FindBluetoothRadioAsync() {
        for (auto const& radio : co_await Radio::GetRadiosAsync()) {
            if (radio.Kind() == RadioKind::Bluetooth) co_return radio;
        }
        co_return nullptr;
    }

    // The same as the Bluetooth toggle in quick settings. Fails if "Let apps control device radios"
    // is off in Windows privacy settings or the adapter is disabled in Device Manager.
    winrt::Windows::Foundation::IAsyncOperation<bool> TurnOnAsync(Radio radio) {
        if (co_await Radio::RequestAccessAsync() != RadioAccessStatus::Allowed) co_return false;
        co_return co_await radio.SetStateAsync(RadioState::On) == RadioAccessStatus::Allowed;
    }

    wchar_t const* LinkName(LinkState link) {
        switch (link) {
        case LinkState::Disconnected: return L"Disconnected";
        case LinkState::Connecting:   return L"Connecting";
        case LinkState::Connected:    return L"Connected";
        case LinkState::NotFound:     return L"NotFound";
        }
        return L"?";
    }

    wchar_t const* AclName(BluetoothDevice const& device) {
        if (!device) return L"unknown";
        return device.ConnectionStatus() == BluetoothConnectionStatus::Connected ? L"connected" : L"disconnected";
    }
}

Engine::Engine(winrt::Windows::System::DispatcherQueue uiQueue)
    : m_uiQueue(std::move(uiQueue))
{
    // Client callbacks run on background threads and may arrive even during
    // shutdown. So they do not touch Engine here at all: they only put
    // work on the UI thread queue, which stops running once the message loop exits.
    auto queue = m_uiQueue;

    m_client->OnBattery = [queue, this](XiaomiMma::BatteryInfo const& battery) {
        queue.TryEnqueue([this, battery] {
            m_state.battery = battery;
            NotifyChanged();
        });
    };
    m_client->OnAnc = [queue, this](XiaomiMma::AncMode mode) {
        queue.TryEnqueue([this, mode] {
            // Came from the earbuds: a response, a gesture switch or a confirmation of our command
            m_confirmedAnc = mode;
            m_state.anc = mode;
            if (m_state.ancPending) FinishAncRequest(true);
            NotifyChanged();
        });
    };
    m_client->OnAncLevel = [queue, this](XiaomiMma::AncMode mode, uint8_t level) {
        auto index = static_cast<size_t>(mode);
        if (index >= std::tuple_size_v<AncLevels>) return;
        queue.TryEnqueue([this, index, level] {
            m_confirmedLevels[index] = level;
            m_state.ancLevels[index] = level;
            NotifyChanged();
        });
    };
    m_client->OnAncWritten = [queue, this](bool ok) {
        queue.TryEnqueue([this, ok] {
            if (!m_state.ancPending) return;
            FinishAncRequest(ok);
            NotifyChanged();
        });
    };
    m_client->OnEq = [queue, this](XiaomiMma::EqPreset preset) {
        queue.TryEnqueue([this, preset] {
            // A read-back after SetEq or the response at connect time: this is the actual preset
            m_confirmedEq = preset;
            m_state.eq = preset;
            if (m_state.eqPending) FinishEqRequest(true);
            NotifyChanged();
        });
    };
    m_client->OnEqWritten = [queue, this](bool ok) {
        queue.TryEnqueue([this, ok] {
            if (!m_state.eqPending) return;
            FinishEqRequest(ok);
            NotifyChanged();
        });
    };
    // All traffic with the earbuds goes to the debugger's Output window (or DebugView)
    m_client->OnRawBytes = [](bool outgoing, std::vector<uint8_t> const& bytes) {
        std::wstring hex;
        for (uint8_t b : bytes) hex += std::format(L"{:02X} ", b);
        Log(L"{} {}", outgoing ? L">>" : L"<<", hex);
    };
    m_client->OnLog = [](std::wstring const& text) { Log(L"{}", text); };
    m_client->OnTargetInfoReply = [queue, this] {
        queue.TryEnqueue([this] { OnTargetInfoReply(); });
    };
    m_client->OnDisconnected = [queue, this] {
        queue.TryEnqueue([this] {
            Log(L"Earbuds disconnected (ACL {})", AclName(m_device));
            // The channel can drop while Windows keeps the earbuds, for example when the earbud that
            // leads the pair goes into the case and the other one takes over. No Windows event follows,
            // so reconnect from here; the first attempt waits a moment for the new lead earbud.
            LinkLost(L"RFCOMM socket closed");
        });
    };

    m_firstReplyTimeout = m_uiQueue.CreateTimer();
    m_firstReplyTimeout.Interval(kFirstReplyTimeout);
    m_firstReplyTimeout.IsRepeating(false);
    m_firstReplyTimeout.Tick([this](auto&&, auto&&) {
        if (m_state.link != LinkState::Connecting) return;
        Log(L"No reply to GetTargetInfo within {} s: closing the socket", kFirstReplyTimeout.count());
        m_client->Close();
        LinkLost(L"the earbuds did not answer on the new socket");
    });
    m_keepalive = m_uiQueue.CreateTimer();
    m_keepalive.Interval(kKeepaliveInterval);
    m_keepalive.IsRepeating(true);
    m_keepalive.Tick([this](auto&&, auto&&) { KeepaliveTick(); });

    m_ancTimeout = m_uiQueue.CreateTimer();
    m_ancTimeout.Interval(kAncResponseTimeout);
    m_ancTimeout.IsRepeating(false);
    m_autoConnect = m_uiQueue.CreateTimer();
    m_autoConnect.Interval(kAutoConnectDelay);
    m_autoConnect.IsRepeating(false);
    m_autoConnect.Tick([this](auto&&, auto&&) {
        bool go = CanAutoConnect();
        Log(L"Auto-connect timer: link {}, user disconnected {} -> {}", LinkName(m_state.link), m_userDisconnected,
            go ? L"connecting" : L"skipped");
        if (go) ConnectAsync();
    });

    m_ancTimeout.Tick([this](auto&&, auto&&) {
        if (!m_state.ancPending) return;
        Log(L"ANC command timed out");
        FinishAncRequest(false);
        NotifyChanged();
    });

    m_eqTimeout = m_uiQueue.CreateTimer();
    m_eqTimeout.Interval(kAncResponseTimeout);
    m_eqTimeout.IsRepeating(false);
    m_eqTimeout.Tick([this](auto&&, auto&&) {
        if (!m_state.eqPending) return;
        Log(L"EQ command timed out");
        FinishEqRequest(false);
        NotifyChanged();
    });
}

Engine::~Engine() {
    m_ancTimeout.Stop();
    m_eqTimeout.Stop();
    m_autoConnect.Stop();
    m_firstReplyTimeout.Stop();
    m_keepalive.Stop();
    if (m_device) m_device.ConnectionStatusChanged(m_deviceStatusToken);
    if (m_radio) m_radio.StateChanged(m_radioStateToken);
    m_client->Close();
}

void Engine::Initialize() {
    ConnectAsync();
}

void Engine::Reconnect() {
    m_userDisconnected = false;
    ResetRetries(L"user asked to connect");
    ConnectAsync(true);
}

// Like Disconnect in Windows Bluetooth settings: the control channel and the audio go,
// the earbuds stay paired and wait for Connect
void Engine::Disconnect() {
    if (m_state.link != LinkState::Connected) return;
    Log(L"Disconnecting on request");
    m_userDisconnected = true;
    m_autoConnect.Stop();
    m_client->Close(); // does not call OnDisconnected
    try {
        int profiles = BluetoothAudio::Disconnect(m_deviceAddress);
        Log(L"Bluetooth audio disconnect reached {} profile(s)", profiles);
    }
    catch (winrt::hresult_error const& ex) {
        Log(L"Bluetooth audio disconnect error: {}", ex.message().c_str());
    }
    SetLink(LinkState::Disconnected, L"user pressed Disconnect");
}

bool Engine::CanAutoConnect() const {
    return !m_userDisconnected && (m_state.link == LinkState::NotFound || m_state.link == LinkState::Disconnected);
}

void Engine::StartAutoConnect(std::chrono::milliseconds delay) {
    m_autoConnect.Stop();
    m_autoConnect.Interval(delay);
    m_autoConnect.Start();
}

void Engine::ScheduleRetry(std::wstring_view why) {
    if (m_retryCount >= kMaxRetries) {
        Log(L"No retry after {}: {} attempts failed, waiting for Windows", why, m_retryCount);
        return;
    }
    auto delay = std::min<std::chrono::milliseconds>(kAutoConnectDelay * (1 << m_retryCount), kMaxRetryDelay);
    ++m_retryCount;
    Log(L"Retry {}/{} in {} ms after {}", m_retryCount, kMaxRetries, delay.count(), why);
    StartAutoConnect(delay);
}

void Engine::RetryIfWindowsHasEarbuds(std::wstring_view why) {
    // Turning Bluetooth off closes the socket a moment before Windows reports the radio off, so the
    // radio is checked here and its off event also cancels a retry that is already scheduled
    bool radioOn = !m_radio || m_radio.State() == RadioState::On;
    bool aclConnected = m_device && m_device.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    if (radioOn && aclConnected && CanAutoConnect()) {
        ScheduleRetry(why);
        return;
    }
    Log(L"No retry after {}: Bluetooth {}, ACL {}, user disconnected {}", why, radioOn ? L"on" : L"off",
        AclName(m_device), m_userDisconnected);
}

void Engine::ResetRetries(std::wstring_view why) {
    if (m_retryCount) Log(L"Retry count reset: {}", why);
    m_retryCount = 0;
}

winrt::fire_and_forget Engine::ConnectAsync(bool userRequest) {
    if (m_state.link == LinkState::Connecting) {
        Log(L"Connect ({}) ignored: an attempt is already running", userRequest ? L"user" : L"auto");
        co_return;
    }
    Log(L"Connect ({}): ACL {}, user disconnected {}, retries {}", userRequest ? L"user" : L"auto",
        AclName(m_device), m_userDisconnected, m_retryCount);
    if (m_state.error == EngineError::BluetoothOff) m_state.error = EngineError::None;
    SetLink(LinkState::Connecting, userRequest ? L"user asked to connect" : L"automatic attempt");

    if (!m_radio) {
        try {
            m_radio = co_await FindBluetoothRadioAsync();
        }
        catch (winrt::hresult_error const& ex) {
            Log(L"Bluetooth adapter lookup error: {}", ex.message().c_str());
        }
        co_await winrt::resume_foreground(m_uiQueue);
        if (m_radio) WatchRadio();
    }

    // With Bluetooth off there is nothing to connect to. Only a request from the user turns it on:
    // the app switching a radio on by itself (at startup, on auto-reconnect) would be a surprise.
    if (m_radio && m_radio.State() != RadioState::On) {
        bool on = false;
        if (userRequest) {
            Log(L"Bluetooth is off, turning it on");
            try {
                on = co_await TurnOnAsync(m_radio);
                if (on) co_await winrt::resume_after(kBluetoothStartDelay);
            }
            catch (winrt::hresult_error const& ex) {
                Log(L"Bluetooth turn on error: {}", ex.message().c_str());
            }
            co_await winrt::resume_foreground(m_uiQueue);
        }
        if (!on) {
            Log(L"Bluetooth is off");
            m_state.error = EngineError::BluetoothOff;
            SetLink(LinkState::Disconnected, L"Bluetooth is off");
            co_return;
        }
    }

    // Keep looking among paired devices until found: the earbuds may be paired after startup
    if (!m_deviceAddress) {
        uint64_t found = 0;
        try {
            found = co_await XiaomiBudsClient::FindPairedAsync([](std::wstring const& text) { Log(L"{}", text); });
        }
        catch (winrt::hresult_error const& ex) {
            Log(L"Device search error: {}", ex.message().c_str());
        }
        co_await winrt::resume_foreground(m_uiQueue);

        if (!found) {
            Log(L"No paired earbuds found");
            SetLink(LinkState::NotFound, L"no paired earbuds");
            co_return;
        }
        Log(L"Found earbuds: {:012X}", found);
        m_deviceAddress = found;
        // Awaited: the check below needs to know whether Windows has the earbuds connected
        co_await WatchDeviceAsync();
        co_await winrt::resume_foreground(m_uiQueue);
    }

    // Automatic attempts only follow Windows. Opening RFCOMM pages the earbuds, so an attempt while
    // Windows has them disconnected could pull them back after Disconnect or away from a phone.
    if (!userRequest && m_device && m_device.ConnectionStatus() != BluetoothConnectionStatus::Connected) {
        SetLink(LinkState::Disconnected, L"automatic attempt, but Windows has not connected the earbuds");
        co_return;
    }

    // After Disconnect (ours or in Windows settings) Windows does not bring the audio back by itself.
    // Ask it to, the same as Connect in Bluetooth settings; for connected earbuds this changes nothing.
    if (userRequest) {
        bool aclConnected = m_device && m_device.ConnectionStatus() == BluetoothConnectionStatus::Connected;
        Log(L"Bluetooth audio connect: ACL {} -> {}", AclName(m_device), aclConnected ? L"skipped" : L"requesting");
        if (!aclConnected) {
            try {
                int profiles = BluetoothAudio::Connect(m_deviceAddress);
                Log(L"Bluetooth audio connect reached {} profile(s)", profiles);
                if (profiles > 0) {
                    co_await winrt::resume_after(kAutoConnectDelay);
                    co_await winrt::resume_foreground(m_uiQueue);
                }
            }
            catch (winrt::hresult_error const& ex) {
                Log(L"Bluetooth audio connect error: {}", ex.message().c_str());
            }
        }
    }

    bool ok = false;
    m_firstReply = false; // the reply may come before this coroutine is back on the UI thread
    try {
        ok = co_await m_client->ConnectAsync(m_deviceAddress);
    }
    catch (winrt::hresult_error const& ex) {
        Log(L"Connect error: {}", ex.message().c_str());
    }
    co_await winrt::resume_foreground(m_uiQueue);

    if (!ok) {
        Log(L"Connect: failed");
        // Windows considers the earbuds connected but RFCOMM did not open: the channel has not been
        // released yet (the previous copy of the app has just closed it) or the earbuds are still
        // settling after leaving the case. Try again with a growing delay, up to a limit.
        LinkLost(L"RFCOMM did not open");
        co_return;
    }
    if (m_state.link != LinkState::Connecting) {
        // The new socket closed before we got here; OnDisconnected has already dealt with it
        Log(L"Connect: socket open, but the link is already {}", LinkName(m_state.link));
        co_return;
    }
    if (m_firstReply) {
        FinishConnect();
        co_return;
    }
    Log(L"Connect: socket open, waiting for the reply to GetTargetInfo");
    m_firstReplyTimeout.Start();
}

void Engine::OnTargetInfoReply() {
    if (m_state.link == LinkState::Connecting) {
        m_firstReply = true;
        // Not running yet = ConnectAsync has not seen the open socket yet and finishes the connection itself
        if (m_firstReplyTimeout.IsRunning()) {
            m_firstReplyTimeout.Stop();
            FinishConnect();
        }
        return;
    }
    if (m_state.link != LinkState::Connected) return;
    if (m_keepalivePending) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - m_keepaliveSentAt).count();
        if (m_keepaliveMissed) Log(L"Keepalive: reply in {} ms, after {} missed", ms, m_keepaliveMissed);
        else Log(L"Keepalive: reply in {} ms", ms);
    }
    m_keepalivePending = false;
    m_keepaliveMissed = 0;
}

void Engine::FinishConnect() {
    SetLink(LinkState::Connected, L"the earbuds answered GetTargetInfo");
    ResetRetries(L"connected");
    m_keepalivePending = false;
    m_keepaliveMissed = 0;
    m_keepalive.Start();
}

void Engine::KeepaliveTick() {
    if (m_state.link != LinkState::Connected) {
        m_keepalive.Stop();
        return;
    }
    if (m_keepalivePending) {
        ++m_keepaliveMissed;
        Log(L"Keepalive: no reply, missed {} in a row", m_keepaliveMissed);
        if (m_keepaliveMissed >= kKeepaliveMaxMissed) {
            Log(L"Keepalive: closing the socket");
            m_client->Close(); // does not call OnDisconnected
            LinkLost(L"the earbuds stopped answering the keepalive");
            return;
        }
    }
    m_keepalivePending = true;
    m_keepaliveSentAt = std::chrono::steady_clock::now();
    Log(L"Keepalive: sent");
    m_client->RequestBattery(); // GetTargetInfo: the answer also refreshes the battery
}

void Engine::LinkLost(std::wstring_view why) {
    SetLink(LinkState::Disconnected, why);
    RetryIfWindowsHasEarbuds(why);
}

winrt::Windows::Foundation::IAsyncAction Engine::WatchDeviceAsync() {
    BluetoothDevice device{ nullptr };
    try {
        device = co_await BluetoothDevice::FromBluetoothAddressAsync(m_deviceAddress);
    }
    catch (winrt::hresult_error const& ex) {
        Log(L"Device lookup error: {}", ex.message().c_str());
    }
    co_await winrt::resume_foreground(m_uiQueue);
    if (!device) co_return;

    m_device = device;
    Log(L"Watching the device: '{}', ACL {}", m_device.Name().c_str(), AclName(m_device));
    auto queue = m_uiQueue;
    m_deviceStatusToken = m_device.ConnectionStatusChanged([queue, this](BluetoothDevice const& sender, auto&&) {
        bool connected = sender.ConnectionStatus() == BluetoothConnectionStatus::Connected;
        queue.TryEnqueue([this, connected] {
            if (!connected) {
                // Windows let go of the earbuds (case, Bluetooth settings, our own Disconnect has
                // completed): from now on the app follows Windows again
                m_autoConnect.Stop();
                if (m_userDisconnected) Log(L"Windows disconnected the earbuds: clearing the user Disconnect");
                m_userDisconnected = false;
            }
            // A change reported by Windows starts the retry budget over. During an attempt that
            // is all there is to do: if the attempt fails, it schedules the retry itself.
            if (connected) ResetRetries(L"Windows connected the earbuds");
            bool go = connected && CanAutoConnect();
            Log(L"Windows: ACL {} (link {}, user disconnected {}) -> {}", connected ? L"connected" : L"disconnected",
                LinkName(m_state.link), m_userDisconnected,
                go ? L"auto-connect in 1.5 s"
                : connected && m_state.link == LinkState::Connecting ? L"retry if the current attempt fails"
                : L"ignored");
            if (go) StartAutoConnect(kAutoConnectDelay);
        });
    });
}

// Bluetooth switched outside the app (quick settings etc.): say so when it goes off,
// connect without waiting for a click when it comes back
void Engine::WatchRadio() {
    auto queue = m_uiQueue;
    m_radioStateToken = m_radio.StateChanged([queue, this](Radio const& sender, auto&&) {
        bool on = sender.State() == RadioState::On;
        queue.TryEnqueue([this, on] {
            Log(L"Windows: Bluetooth {} (link {}, user disconnected {})", on ? L"on" : L"off",
                LinkName(m_state.link), m_userDisconnected);
            if (!on) {
                // Nothing to connect to until it is back on, and the on event starts an attempt itself
                if (m_autoConnect.IsRunning()) {
                    m_autoConnect.Stop();
                    Log(L"Scheduled attempt cancelled: Bluetooth is off");
                }
                if (m_state.link == LinkState::Connecting) return; // our own attempt deals with it
                m_state.error = EngineError::BluetoothOff;
                NotifyChanged();
                return;
            }
            if (m_state.error == EngineError::BluetoothOff) {
                m_state.error = EngineError::None;
                NotifyChanged();
            }
            ResetRetries(L"Bluetooth turned on");
            if (!CanAutoConnect()) return;
            Log(L"Bluetooth turned on, connecting");
            StartAutoConnect(kAutoConnectDelay);
        });
    });
}

void Engine::SetAncMode(AncModes mode) {
    if (m_state.link != LinkState::Connected || m_state.ancPending) return;
    if (m_state.anc == mode) return;

    // Optimistically show the new mode right away; FinishAncRequest rolls it back on failure
    m_state.anc = mode;
    m_state.ancPending = true;
    m_state.error = EngineError::None;
    m_ancTimeout.Start();
    NotifyChanged();
    m_client->SetAnc(mode);
}

void Engine::SetAncLevel(uint8_t level) {
    if (m_state.link != LinkState::Connected || m_state.ancPending) return;
    if (!m_state.anc || *m_state.anc == AncModes::Off) return;

    auto mode = *m_state.anc;
    auto& current = m_state.ancLevels[static_cast<size_t>(mode)];
    if (current == level) return;

    // A level only applies when the mode is switched on, so the client sends F2 (store) + 0x08 (switch)
    current = level;
    m_state.ancPending = true;
    m_state.error = EngineError::None;
    m_ancTimeout.Start();
    NotifyChanged();
    m_client->SetAnc(mode, level);
}

void Engine::SetEqPreset(XiaomiMma::EqPreset preset) {
    if (m_state.link != LinkState::Connected || m_state.eqPending) return;
    if (m_state.eq == preset) return;

    // Optimistically show it right away; FinishEqRequest rolls it back on failure
    m_state.eq = preset;
    m_state.eqPending = true;
    m_state.error = EngineError::None;
    m_eqTimeout.Start();
    NotifyChanged();
    m_client->SetEq(preset);
}

void Engine::FinishEqRequest(bool ok) {
    m_eqTimeout.Stop();
    m_state.eqPending = false;
    if (ok) {
        m_confirmedEq = m_state.eq;
    }
    else {
        m_state.eq = m_confirmedEq;
        m_state.error = EngineError::EqWriteFailed;
    }
}

void Engine::FinishAncRequest(bool ok) {
    m_ancTimeout.Stop();
    m_state.ancPending = false;
    if (ok) {
        m_confirmedAnc = m_state.anc;
        m_confirmedLevels = m_state.ancLevels;
        m_state.error = EngineError::None;
    }
    else {
        m_state.anc = m_confirmedAnc;
        m_state.ancLevels = m_confirmedLevels;
        m_state.error = EngineError::AncWriteFailed;
    }
}

void Engine::SetLink(LinkState link, std::wstring_view reason) {
    Log(L"Link {} -> {}: {}", LinkName(m_state.link), LinkName(link), reason);
    m_state.link = link;
    if (link != LinkState::Connecting) m_firstReplyTimeout.Stop();
    if (link != LinkState::Connected) m_keepalive.Stop();
    if (link == LinkState::Connected) {
        m_state.error = EngineError::None;
    }
    else {
        m_ancTimeout.Stop();
        m_eqTimeout.Stop();
        m_state.ancPending = false;
        m_state.eqPending = false;
    }
    if (link == LinkState::Disconnected || link == LinkState::NotFound) {
        // Stale percentages and mode would be misleading
        m_state.battery = {};
        m_state.anc.reset();
        m_confirmedAnc.reset();
        m_state.ancLevels = {};
        m_confirmedLevels = {};
        m_state.eq.reset();
        m_confirmedEq.reset();
    }
    NotifyChanged();
}

void Engine::NotifyChanged() {
    if (onStateChanged) onStateChanged();
}
