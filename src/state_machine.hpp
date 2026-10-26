#pragma once

#include "configuration.hpp"
#include "logger.hpp"
#include "persistence.hpp"
#include "smb.hpp"
#include "system.hpp"
#include "utils.hpp"

#include <sys/mount.h>
#include <sys/stat.h> 

#include <phosphor-logging/redfish_event_log.hpp>
#include <sdbusplus/asio/object_server.hpp>

#include <cerrno>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

using namespace phosphor::logging;
struct MountPointStateMachine :
    std::enable_shared_from_this<MountPointStateMachine>
{
    // Bound for the LastError D-Bus property. bmcweb copies this text into
    // the Redfish error body.
    static constexpr std::size_t lastErrorMaxBytes = 512;

    struct InvalidStateError : std::runtime_error
    {
        InvalidStateError(const char* what) : std::runtime_error(what)
        {}
    };

    struct Error
    {
        std::errc code;
        std::string message;
    };

    // ReadyState error when a local file is outside AllowedLocalMountPoints.
    // Startup replay matches on it to drop the saved mount.
    static constexpr std::string_view localMountNotAllowedError =
        "Local file is not a valid mount point";

    struct BasicState
    {
        BasicState(MountPointStateMachine& machine,
                   const char* stateName = nullptr) :
            machine{machine},
            stateName{stateName}
        {
            if (stateName != nullptr)
            {
                LogMsg(Logger::Debug, machine.name, " State changed to ",
                       stateName);
            }
        }

        BasicState(const BasicState& state) :
            machine{state.machine}, stateName{state.stateName}
        {}

        BasicState(const BasicState& state, const char* stateName) :
            machine{state.machine}, stateName{stateName}
        {
            LogMsg(Logger::Debug, machine.name, " State changed to ",
                   stateName);
        }

        BasicState& operator=(BasicState&& state)
        {
            machine = std::move(state.machine);
            stateName = std::move(state.stateName);
            return *this;
        }

        virtual void onEnter(){};

        MountPointStateMachine& machine;
        const char* stateName = nullptr;
    };

    struct InitialState : public BasicState
    {
        InitialState(const BasicState& state) :
            BasicState(state, __FUNCTION__){};
        InitialState(MountPointStateMachine& machine) :
            BasicState(machine, __FUNCTION__){};
    };

    struct ReadyState : public BasicState
    {
        ReadyState(const BasicState& state) : BasicState(state, __FUNCTION__){};

        ReadyState(const BasicState& state, const std::errc& ec,
                   const std::string& message) :
            BasicState(state, __FUNCTION__),
            error{{ec, message}}
        {
            // Keep a bounded copy for the LastError D-Bus property. bmcweb
            // reads it after Mount returns so the Redfish error can carry
            // this text instead of a blank InternalError.
            machine.lastError = message.size() <= lastErrorMaxBytes
                                    ? message
                                    : message.substr(0, lastErrorMaxBytes);
            LogMsg(Logger::Error, state.machine.name,
                   " Errno = ", static_cast<int>(ec), " : ", message);
        };

        virtual void onEnter()
        {
            if (machine.target)
            {
                // Cleanup after previously mounted device
                if (machine.target->mountDir)
                {
                    SmbShare::unmount(*machine.target->mountDir);
                }

                machine.target.reset();
            }
        }

        std::optional<Error> error;
    };

    struct ActivatingState : public BasicState
    {
        ActivatingState(const BasicState& state) :
            BasicState(state, __FUNCTION__)
        {}

        virtual void onEnter()
        {
            // Reset previous exit code and failure flags
            machine.exitCode = -1;
            machine.authFailure = false;
            machine.certFailure = false;
            machine.nbdLinkLossLine.clear();
            machine.childErrorLine.clear();
            machine.lastError.clear();

            machine.emitActivationStartedEvent();
        }
    };

    struct WaitingForGadgetState : public BasicState
    {
        WaitingForGadgetState(const BasicState& state) :
            BasicState(state, __FUNCTION__)
        {}

        std::weak_ptr<Process> process;
    };

    struct ActiveState : public BasicState
    {
        ActiveState(const BasicState& state) : BasicState(state, __FUNCTION__)
        {}
        ActiveState(const WaitingForGadgetState& state) :
            BasicState(state, __FUNCTION__), process{state.process} {};

        virtual void onEnter() override
        {
            machine.lastError.clear();

            // Persistence hook #2 : on every successful
            // transition to Active, save state for mounts that have opted
            // into BMC-reboot persistence.
            //
            // Eligibility is persistence::shouldPersist(): the D-Bus
            // EjectPolicy property is "Persistent" (bmcweb maps the Redfish
            // VirtualMedia EjectPolicy resource property to it), for file://
            // and https://. SMB mounts are temporary, even for guests.
            // AllowedLocalMountPoints only restricts local paths.
            //
            // The write is best-effort: a persistence failure must NOT
            // fail the mount the user just requested. We also rewrite on
            // the startup-replay path — the content is identical to what
            // we just loaded, and rewriting is the simplest way to
            // self-heal a partially written file from a previous boot.
            if (!machine.target)
            {
                return;
            }
            const auto& url = machine.target->imgUrl;
            const bool hasCredentials = machine.target->credentials != nullptr;
            if (persistence::shouldPersist(machine.persistent, hasCredentials,
                                           url))
            {
                if (persistence::writeState(machine.name, url,
                                            machine.target->rw,
                                            machine.verifyCertificate))
                {
                    return;
                }
                // The save failed. Keep the descriptor only if it already
                // describes this mount, as on the replay path.
                const auto saved = persistence::loadState(machine.name);
                if (saved && saved->imageUrl == url &&
                    saved->rw == machine.target->rw &&
                    saved->verifyCertificate == machine.verifyCertificate)
                {
                    return;
                }
            }
            // A descriptor left by an earlier mount must not replay over the
            // media that replaced it.
            persistence::clearState(machine.name);
        }

        std::weak_ptr<Process> process;
    };

    struct WaitingForProcessEndState : public BasicState
    {
        WaitingForProcessEndState(const BasicState& state) :
            BasicState(state, __FUNCTION__)
        {}
        WaitingForProcessEndState(const ActiveState& state) :
            BasicState(state, __FUNCTION__), process{state.process}
        {}
        WaitingForProcessEndState(const WaitingForGadgetState& state) :
            BasicState(state, __FUNCTION__), process{state.process}
        {}

        std::weak_ptr<Process> process;
    };

    using State = std::variant<InitialState, ReadyState, ActivatingState,
                               WaitingForGadgetState, ActiveState,
                               WaitingForProcessEndState>;

    struct BasicEvent
    {
        BasicEvent(const char* eventName) : eventName(eventName)
        {}

        inline void transitionError(const char* en, const BasicState& state)
        {
            LogMsg(Logger::Critical, state.machine.name, " Unexpected event ",
                   eventName, " received in ", state.stateName,
                   "state. Review and correct state transisions.");
        }
        virtual State operator()(const InitialState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        virtual State operator()(const ReadyState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        virtual State operator()(const ActivatingState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        virtual State operator()(const WaitingForGadgetState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        virtual State operator()(const ActiveState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        virtual State operator()(const WaitingForProcessEndState& state)
        {
            transitionError(eventName, state);
            return state;
        }
        const char* eventName;
    };

    struct RegisterDbusEvent : public BasicEvent
    {
        RegisterDbusEvent(
            std::shared_ptr<sdbusplus::asio::connection> bus,
            std::shared_ptr<sdbusplus::asio::object_server> objServer) :
            BasicEvent(__FUNCTION__),
            bus(bus), objServer(objServer),
            emitMountEvent(std::move(emitMountEvent))
        {}

        State operator()(const InitialState& state)
        {
            const bool isLegacy =
                (state.machine.config.mode == Configuration::Mode::legacy);
            addMountPointInterface(state);
            addProcessInterface(state);
            addServiceInterface(state, isLegacy);
            // Workaround for HSD18020136609. Details in system.hpp.
            UdevGadget::forceUdevChange();
            UdevGadget::setMaxSectorsKb();
            return ReadyState(state);
        }

        template <typename AnyState>
        State operator()(const AnyState& state)
        {
            LogMsg(Logger::Critical, state.machine.name,
                   " If you receiving this error, this means "
                   "your FSM is broken. Rethink!");
            return InitialState(state);
        }

      private:
        std::string getObjectPath(const MountPointStateMachine& machine)
        {
            LogMsg(Logger::Debug, "getObjectPath entry()");
            return machine.getObjectPath();
        }

        std::string getObjectPath(const InitialState& state)
        {
            return getObjectPath(state.machine);
        }

        void addProcessInterface(const InitialState& state)
        {
            std::string objPath = getObjectPath(state);

            auto processIface = objServer->add_interface(
                objPath + state.machine.name,
                "xyz.openbmc_project.VirtualMedia.Process");

            processIface->register_property(
                "Active", bool(false),
                [](const bool& req, bool& property) { return 0; },
                [&machine = state.machine](const bool& property) {
                    if (std::get_if<ActiveState>(&machine.state))
                    {
                        return true;
                    }
                    else
                    {
                        return false;
                    }
                });
            processIface->register_property(
                "ExitCode", int32_t(0),
                [](const int32_t& req, int32_t& property) { return 0; },
                [&machine = state.machine](const int32_t& property) {
                    return machine.exitCode;
                });
            processIface->register_property(
                "CDInstance", int32_t(2),
                [](const int32_t& req, int32_t& property) {
                    property = req;
                    return req;
                },
                [](int32_t& property) -> int32_t { return property; });
            processIface->initialize();
        }

        void addMountPointInterface(const InitialState& state)
        {
            std::string objPath = getObjectPath(state);

            auto iface = objServer->add_interface(
                objPath + state.machine.name,
                "xyz.openbmc_project.VirtualMedia.MountPoint");
            iface->register_property(
                "Device", state.machine.config.nbdDevice.to_string());
            iface->register_property("EndpointId",
                                     state.machine.config.endPointId);
            iface->register_property("Socket", state.machine.config.unixSocket);

            iface->register_property(
                "ImageURL", std::string(""),
                [](const std::string& req, std::string& property) {
                    property = req;
                    return -1;
                },
                [&machine = state.machine](const std::string& property) {
                    if (std::get_if<ActiveState>(&machine.state) &&
                        machine.target)
                    {
                        return std::string(machine.target->imgUrl);
                    }
                    else
                    {
                        return std::string("");
                    }
                });
            iface->register_property(
                "User", std::string(""),
                [](const std::string& req, std::string& property) {
                    property = req;
                    return -1;
                },
                // Read username from the per-mount credentials, not a global.
                [&machine = state.machine](const std::string& property) {
                    if (std::get_if<ActiveState>(&machine.state) &&
                        machine.target && machine.target->credentials)
                    {
                        return machine.target->credentials->user();
                    }
                    return std::string("");
                });
            iface->register_property(
                "LastError", std::string(""),
                [](const std::string& req, std::string& property) {
                    property = req;
                    return -1;
                },
                [&machine = state.machine](const std::string& property) {
                    return machine.lastError;
                });
            // Throw on rejected writes: sdbusplus versions with bool setters
            // interpret a negative errno as success.
            iface->register_property(
                "VerifyCertificate", bool(false),
                [&machine = state.machine](const bool& req, bool& property) {
                    if (!std::get_if<ReadyState>(&machine.state))
                    {
                        LogMsg(Logger::Error, machine.name,
                               " VerifyCertificate cannot be changed while"
                               " mount is in progress or media is mounted");
                        throw sdbusplus::exception::SdBusError(
                            EPERM, "VerifyCertificate requires an idle slot");
                    }
                    property = req;
                    machine.verifyCertificate = req;
                    return 1;
                },
                [&machine = state.machine](const bool& property) {
                    return machine.verifyCertificate;
                });
            // Redfish VirtualMedia EjectPolicy (v1_6_0) enum names. Only
            // "Persistent" is implemented; "" maps to a null Redfish value
            // (ejected on BMC reboot). OnPowerOff, Session, Timed and AfterUse
            // are rejected rather than silently ignored. Like the Redfish
            // property it is a slot setting and survives eject. Changes are
            // stored separately from the firmware's default configuration.
            iface->register_property(
                "EjectPolicy", std::string(),
                [&machine = state.machine](const std::string& req,
                                           std::string& property) {
                if (!std::get_if<ReadyState>(&machine.state))
                {
                    LogMsg(Logger::Error, machine.name,
                           " EjectPolicy cannot be changed while"
                           " mount is in progress or media is mounted");
                    throw sdbusplus::exception::SdBusError(
                        EPERM, "EjectPolicy requires an idle slot");
                }
                if (req != ejectPolicyPersistent && !req.empty())
                {
                    LogMsg(Logger::Error, machine.name, " EjectPolicy '", req,
                           "' is not supported");
                    throw sdbusplus::exception::SdBusError(
                        EINVAL, "Unsupported EjectPolicy");
                }
                const bool persistent = (req == ejectPolicyPersistent);
                // Writing "" to an unconfigured slot is an explicit opt-out.
                if (machine.config.persistent != persistent)
                {
                    // Keep the policy unchanged if removal fails.
                    if (!persistent && !persistence::clearState(machine.name))
                    {
                        throw sdbusplus::exception::SdBusError(
                            EIO, "Failed to remove saved mount");
                    }
                    if (!persistence::saveEjectPolicy(machine.name, req))
                    {
                        throw sdbusplus::exception::SdBusError(
                            EIO, "Failed to save EjectPolicy");
                    }
                    machine.persistent = persistent;
                    machine.config.persistent = persistent;
                }
                property = req;
                return 1;
            },
                [&machine = state.machine](const std::string& property) {
                return machine.persistent ? std::string(ejectPolicyPersistent)
                                          : std::string();
            });
            iface->register_property(
                "WriteProtected", bool(true),
                [](const bool& req, bool& property) { return 0; },
                [&machine = state.machine](const bool& property) {
                    if (std::get_if<ActiveState>(&machine.state) &&
                        machine.target)
                    {
                        if (!machine.target->rw)
                        {
                            return true;
                        }
                        else
                        {
                            return false;
                        }
                    }
                    else
                    {
                        // Default to read-only when no active session.
                        return true;
                    }
                });

            iface->initialize();
        }

        void addServiceInterface(const InitialState& state, const bool isLegacy)
        {
            const std::string name = "xyz.openbmc_project.VirtualMedia." +
                                     std::string(isLegacy ? "Legacy" : "Proxy");

            const std::string path = getObjectPath(state) + state.machine.name;

            auto iface = objServer->add_interface(path, name);

            // Common unmount
            iface->register_method(
                "Unmount",
                [&machine = state.machine](boost::asio::yield_context yield) {
                    LogMsg(Logger::Info, "[App]: Unmount called on ",
                           machine.name);
                    try
                    {
                        machine.emitUnmountEvent();
                    }
                    catch (InvalidStateError& e)
                    {
                        throw sdbusplus::exception::SdBusError(EPERM, e.what());
                        return false;
                    }

                    boost::asio::steady_timer timer(machine.ioc.get());
                    int waitCnt = 120;
                    while (waitCnt > 0)
                    {
                        if (std::get_if<ReadyState>(&machine.state))
                        {
                            break;
                        }
                        boost::system::error_code ignored_ec;
                        timer.expires_after(std::chrono::milliseconds(100));
                        timer.async_wait(yield[ignored_ec]);
                        waitCnt--;
                    }
                    return true;
                });

            // Common mount
            const auto handleMount = [](boost::asio::yield_context yield,
                                        MountPointStateMachine& machine) {
                try
                {
                    machine.emitMountEvent();
                }
                catch (InvalidStateError& e)
                {
                    machine.lastError = e.what();
                    throw sdbusplus::exception::SdBusError(EPERM, e.what());
                    return false;
                }

                // 12s stays under the usual Redfish client timeout. A longer
                // wait lets the client abort while this slot is still
                // activating, and the retry then fails because the slot is
                // not empty.
                boost::asio::steady_timer timer(machine.ioc.get());
                int waitCnt = 120;
                while (waitCnt > 0)
                {
                    if (auto s = std::get_if<ReadyState>(&machine.state))
                    {
                        if (s->error)
                        {
                            throw sdbusplus::exception::SdBusError(
                                static_cast<int>(s->error->code),
                                machine.lastError.c_str());
                        }
                        if (machine.lastError.empty())
                        {
                            machine.lastError = "Virtual media mount failed";
                        }
                        throw sdbusplus::exception::SdBusError(
                            EIO, machine.lastError.c_str());
                    }
                    if (std::get_if<ActiveState>(&machine.state))
                    {
                        return true;
                    }
                    boost::system::error_code ignored_ec;
                    timer.expires_after(std::chrono::milliseconds(100));
                    timer.async_wait(yield[ignored_ec]);
                    waitCnt--;
                }

                const char* reason =
                    "Timed out waiting for virtual media to become ready";
                machine.lastError = reason;
                if (!std::get_if<ReadyState>(&machine.state))
                {
                    try
                    {
                        machine.emitUnmountEvent();
                    }
                    catch (const InvalidStateError&)
                    {}
                }
                throw sdbusplus::exception::SdBusError(ETIMEDOUT, reason);
            };

            // Mount specialization
            if (isLegacy)
            {
                using sdbusplus::message::unix_fd;
                using optional_fd = std::variant<int, unix_fd>;

                iface->register_method(
                    "Mount", [&machine = state.machine, this, handleMount](
                                 boost::asio::yield_context yield,
                                 std::string imgUrl, bool rw, optional_fd fd) {
                        LogMsg(Logger::Info, "[App]: Mount called on ",
                               getObjectPath(machine), machine.name);

                        std::unique_ptr<utils::CredentialsProvider> credentials;

                        if (std::holds_alternative<unix_fd>(fd))
                        {
                            LogMsg(Logger::Debug, "[App] Extra data available");

                            // Open pipe and prepare output buffer
                            boost::asio::posix::stream_descriptor secretPipe(
                                machine.ioc.get(),
                                dup(std::get<unix_fd>(fd).fd));
                            std::array<char, utils::secretLimit> buf;

                            // Read data
                            auto size = secretPipe.async_read_some(
                                boost::asio::buffer(buf), yield);

                            // Validate number of NULL delimiters, ensures
                            // further operations are safe
                            auto nullCount = std::count(
                                buf.begin(), buf.begin() + size, '\0');
                            if (nullCount != 2)
                            {
                                machine.lastError = "Malformed extra data";
                                throw sdbusplus::exception::SdBusError(
                                    EINVAL, "Malformed extra data");
                            }

                            // First 'part' of payload
                            std::string user(buf.begin());
                            // Second 'part', after NULL delimiter
                            std::string pass(buf.begin() + user.length() + 1);

                            // CIFS mount options are a comma-separated
                            // key=value list, so comma, equals, and newlines
                            // in a credential can inject options. HTTPS
                            // passwords and bearer tokens are not shell
                            // options; only CR/LF can break the header line.
                            // Bearer tokens and API keys routinely contain '='.
                            const bool cifs = imgUrl.starts_with("smb://");
                            auto hasBannedChars = [cifs](const std::string& s) {
                                const char* banned = cifs ? ",=\n\r" : "\n\r";
                                return s.find_first_of(banned) !=
                                       std::string::npos;
                            };
                            if (hasBannedChars(user) || hasBannedChars(pass))
                            {
                                utils::secureCleanup(user);
                                utils::secureCleanup(pass);
                                utils::secureCleanup(buf);
                                machine.lastError =
                                    "Credentials contain invalid characters";
                                throw sdbusplus::exception::SdBusError(
                                    EINVAL,
                                    "Credentials contain invalid characters");
                            }

                            // Encapsulate credentials into safe buffer
                            credentials =
                                std::make_unique<utils::CredentialsProvider>(
                                    std::move(user), std::move(pass));

                            // Cover the tracks
                            utils::secureCleanup(buf);
                        }

                        // machine.target belongs to whichever mount is in
                        // flight (e.g. a startup replay) until the slot is
                        // back in ReadyState, and ActiveState::onEnter()
                        // persists it. Check, assign and emit must not be
                        // separated by a yield.
                        if (!std::get_if<ReadyState>(&machine.state))
                        {
                            throw sdbusplus::exception::SdBusError(
                                EPERM, "Could not mount on not empty slot");
                        }
                        machine.target = {imgUrl, rw};
                        machine.target->credentials = std::move(credentials);

                        try
                        {
                            return handleMount(yield, machine);
                        }
                        catch (...)
                        {
                            throw;
                            return false;
                        }
                    });
            }
            else
            {
                iface->register_method(
                    "Mount", [&machine = state.machine, this,
                              handleMount](boost::asio::yield_context yield) {
                        LogMsg(Logger::Info, "[App]: Mount called on ",
                               getObjectPath(machine), machine.name);

                        return handleMount(yield, machine);
                    });
            }

            iface->initialize();
        }

        std::shared_ptr<sdbusplus::asio::connection> bus;
        std::shared_ptr<sdbusplus::asio::object_server> objServer;
        std::function<void(void)> emitMountEvent;
    };

    struct MountEvent : public BasicEvent
    {
        MountEvent() : BasicEvent(__FUNCTION__)
        {}
        State operator()(const ReadyState& state)
        {
            return ActivatingState(state);
        }

        template <typename AnyState>
        State operator()(const AnyState& state)
        {
            throw InvalidStateError("Could not mount on not empty slot");
        }
    };

    struct UnmountEvent : public BasicEvent
    {
        UnmountEvent() : BasicEvent(__FUNCTION__)
        {}

        static void clearSavedMount(const MountPointStateMachine& machine)
        {
            if (!persistence::clearState(machine.name))
            {
                throw sdbusplus::exception::SdBusError(
                    EIO, "Failed to remove saved mount");
            }
        }

        State operator()(const ActivatingState& state)
        {
            clearSavedMount(state.machine);
            return ReadyState(state);
        }
        State operator()(const WaitingForGadgetState& state)
        {
            clearSavedMount(state.machine);
            state.machine.stopProcess(state.process);
            return WaitingForProcessEndState(state);
        }
        State operator()(const ActiveState& state)
        {
            // emitUnmountEvent clears the descriptor only after we detach.
            if (!state.machine.removeUsbGadget(state))
            {
                throw sdbusplus::exception::SdBusError(
                    EBUSY, "Unable to unmount gadget");
            }
            state.machine.stopProcess(state.process);
            // send an event
            auto dbusObjectPath = state.machine.getObjectPath() + state.machine.name;
            sendEvent(state.machine.bus, MESSAGE_TYPE::RESOURCE_DELETED,
                  Entry::Level::Informational, std::vector<std::string>{}, dbusObjectPath);
            return WaitingForProcessEndState(state);
        }
        State operator()(const WaitingForProcessEndState& state)
        {
            // A retry after detach may still need to remove the descriptor.
            clearSavedMount(state.machine);
            return state;
        }
        State operator()(const ReadyState& state)
        {
            // Startup replay can be waiting between attempts in ReadyState.
            if (state.machine.persistent)
            {
                clearSavedMount(state.machine);
            }
            return state;
        }
    };

    struct SubprocessStoppedEvent : public BasicEvent
    {
        SubprocessStoppedEvent() : BasicEvent(__FUNCTION__)
        {}
        State operator()(const ActivatingState& state)
        {
            return ReadyState(state);
        }
        State operator()(const WaitingForGadgetState& state)
        {
            // authFailure/certFailure share the invalid_argument errc (both
            // are caller-fixable, not server-side faults), but the message
            // strings differ and that message is what actually reaches the
            // operator: it's logged via the ReadyState(ec, message) ctor
            // above and also propagated verbatim as the D-Bus error message
            // in handleMount(), so "TLS certificate verification failed" is
            // distinguishable from "Invalid credentials" end-to-end.
            // Snapshot the kernel log before stopProcess(). That ioctl shuts
            // the NBD socket down and would show up as the cause.
            if (state.machine.authFailure || state.machine.certFailure)
            {
                if (!state.machine.childErrorLine.empty())
                {
                    LogMsg(Logger::Error, state.machine.name, " Child: ",
                           state.machine.childErrorLine);
                }
                state.machine.stopProcess(state.process);
                if (state.machine.authFailure)
                {
                    return ReadyState(state, std::errc::invalid_argument,
                                      "Invalid credentials");
                }
                return ReadyState(state, std::errc::invalid_argument,
                                  "TLS certificate verification failed");
            }
            const std::string summary =
                state.machine.lostNbdConnectionSummary(
                    "before the mount became ready");
            state.machine.stopProcess(state.process);
            return ReadyState(state, std::errc::io_error, summary);
        }
        State operator()(const ActiveState& state)
        {
            const std::string summary =
                state.machine.lostNbdConnectionSummary(
                    "while media was mounted");
            if (!state.machine.removeUsbGadget(state))
            {
                return ReadyState(state, std::errc::device_or_resource_busy,
                                  "Unable to unmount gadget");
            }
            return ReadyState(state, std::errc::io_error, summary);
        }
        State operator()(const WaitingForProcessEndState& state)
        {
            return ReadyState(state);
        }
    };

    struct ActivationStartedEvent : public BasicEvent
    {
        ActivationStartedEvent() : BasicEvent(__FUNCTION__)
        {}
        State operator()(const ActivatingState& state)
        {
            if (state.machine.config.mode == Configuration::Mode::proxy)
            {
                return activateProxyMode(state);
            }
            return activateLegacyMode(state);
        }

        State activateProxyMode(const ActivatingState& state)
        {
            auto process = std::make_shared<Process>(
                state.machine.ioc.get(), state.machine.name,
                "/usr/sbin/nbd-client", state.machine.config.nbdDevice);
            if (!process)
            {
                return ReadyState(state, std::errc::operation_canceled,
                                  "Failed to allocate process");
            }
            if (!process->spawn(
                    Configuration::MountPoint::toArgs(state.machine.config),
                    [&machine = state.machine](
                        int exitCode, bool isReady, bool authFailure,
                        bool certFailure, std::string nbdLinkLossLine,
                        std::string childErrorLine) {
                        machine.completeChildProcess(
                            exitCode, isReady, authFailure, certFailure,
                            std::move(nbdLinkLossLine),
                            std::move(childErrorLine));
                    }))
            {
                return ReadyState(state, std::errc::operation_canceled,
                                  "Failed to spawn process");
            }
            auto newState = WaitingForGadgetState(state);
            newState.process = process;
            return newState;
        }

        State activateLegacyMode(const ActivatingState& state)
        {
            LogMsg(
                Logger::Debug, state.machine.name,
                " Mount requested on address: ", state.machine.target->imgUrl,
                " ; RW: ", state.machine.target->rw);

            if (utils::isCifsUrl(state.machine.target->imgUrl))
            {
                return mountSmbShare(state);
            }
            else if (utils::isHttpsUrl(state.machine.target->imgUrl))
            {
                return mountHttpsShare(state);
            }
            else if (utils::isFileUrl(state.machine.target->imgUrl))
            {
                return mountLocalFile(state);
            }

            return ReadyState(state, std::errc::invalid_argument,
                              "URL not recognized");
        }

        State mountSmbShare(const ActivatingState& state)
        {
            auto mountDir = SmbShare::createMountDir(state.machine.name);
            if (!mountDir)
            {
                return ReadyState(state, std::errc::io_error,
                                  "Failed to create mount directory");
            }

            SmbShare smb(*mountDir);
            fs::path remote = getImagePath(state.machine.target->imgUrl);
            auto remoteParent = "/" + remote.parent_path().string();
            auto localFile = *mountDir / remote.filename();

            LogMsg(Logger::Debug, state.machine.name, " Remote name: ", remote,
                   "\n Remote parent: ", remoteParent,
                   "\n Local file: ", localFile);

            if (!smb.mount(remoteParent, state.machine.target->rw,
                           state.machine.target->credentials))
            {
                fs::remove_all(*mountDir);
                return ReadyState(state, std::errc::invalid_argument,
                                  "Failed to mount CIFS share");
            }

            auto process = spawnNbdKit(state.machine, localFile);
            if (!process)
            {
                SmbShare::unmount(*mountDir);
                return ReadyState(state, std::errc::operation_canceled,
                                  "Unable to setup NbdKit");
            }

            auto newState = WaitingForGadgetState(state);
            newState.process = process;
            newState.machine.target->mountDir = *mountDir;

            return newState;
        }

        State mountHttpsShare(const ActivatingState& state)
        {
            auto& machine = state.machine;

            auto process = spawnNbdKit(machine, machine.target->imgUrl);
            if (!process)
            {
                return ReadyState(state, std::errc::invalid_argument,
                                  "Failed to mount HTTPS share");
            }

            auto newState = WaitingForGadgetState(state);
            newState.process = process;
            return newState;
        }

        State mountLocalFile(const ActivatingState& state)
        {
            auto& machine = state.machine;
            
            fs::path imagePath = getImagePath(state.machine.target->imgUrl);
            
            // Open file using the file descriptor to avoid TOCTOU issues
            int fd = open(imagePath.c_str(), O_RDONLY);
            if (fd < 0)
            {
                LogMsg(Logger::Error, machine.name, 
                    " Failed to open file: ", imagePath, 
                    " errno: ", errno);
                return ReadyState(state, std::errc::no_such_file_or_directory,
                                "Failed to open local file");
            }

            struct stat st;
            if (fstat(fd, &st) < 0) {
                LogMsg(Logger::Error, machine.name, 
                    " Failed to stat file: ", imagePath, 
                    " errno: ", errno);
                return ReadyState(state, std::errc::io_error,
                    "Failed to stat local file");
            }
            off_t fileSize = st.st_size; 
            if (fileSize == 0) {
                LogMsg(Logger::Error, machine.name, 
                    " File is empty: ", imagePath);
                close(fd);
                return ReadyState(state, std::errc::invalid_argument,
                    "File is empty");
            }
            

            State newState = mountFd(state, fd);
            close(fd);
            return newState;
        }

        State mountFd(const ActivatingState& state, int fd)
        {
            auto& machine = state.machine;
             struct stat st;
             if (fstat(fd, &st) != 0)
             {
                 LogMsg(Logger::Error, machine.name, " fstat failed");
                 return ReadyState(state, std::errc::io_error, "Failed to stat file");
             }
             
             // Check it's a regular file (the symlink TARGET must be a regular file)
             if (!S_ISREG(st.st_mode))
             {
                 LogMsg(Logger::Error, machine.name,
                     " Not a regular file: ");
                 return ReadyState(state, std::errc::invalid_argument,
                                 "Path is not a regular file");
             }
 
             //get the canonical path, resolve symbolic links
             std::error_code ec;
             fs::path localFile = fs::canonical(
                 fs::path("/proc/self/fd") / std::to_string(fd), 
                 ec
             );
             if (ec)
             {
                 LogMsg(Logger::Error, machine.name,
                        " Failed to canonicalize path (broken symlink?): ", " error: ", ec.message());
                 return ReadyState(state, std::errc::invalid_argument,
                                   "Failed to canonicalize path");
             }
 
             if (!isLocalMountPointAllowed(state,localFile.string()))
             {
                 LogMsg(Logger::Error, machine.name,
                        " Mount point not allowed: ", localFile);
                 return ReadyState(state, std::errc::invalid_argument,
                                   std::string{localMountNotAllowedError});
             }
 
             LogMsg(Logger::Debug, machine.name,
                    " Mounting local file: ", localFile);
 
             if (machine.target->rw)
             {
                 LogMsg(Logger::Warning, machine.name,
                        " Mounting a local file in read-write mode is not allowed, mounting in read-only mode");
                 machine.target->rw = false;
             }
                    
             // Use nbdkit file plugin to serve the local file
             auto process = spawnNbdKit(machine, fd);
             if (!process)
             {
                 return ReadyState(state, std::errc::invalid_argument,
                                   "Failed to mount local file");
             }
 
             auto newState = WaitingForGadgetState(state);
             newState.process = process;
             return newState;
        }

        static std::shared_ptr<Process>
            spawnNbdKit(MountPointStateMachine& machine,
                        std::unique_ptr<utils::VolatileFile>&& secret,
                        const std::vector<std::string>& params)
        {
            // Investigate
            auto process = std::make_shared<Process>(
                machine.ioc.get(), machine.name, "/usr/sbin/nbdkit",
                machine.config.nbdDevice);
            if (!process)
            {
                LogMsg(Logger::Error, machine.name,
                       " Failed to create Process for: ", machine.name);
                return {};
            }

            // Cleanup of previous socket
            if (fs::exists(machine.config.unixSocket))
            {
                LogMsg(Logger::Debug, machine.name,
                       " Removing previously mounted socket: ",
                       machine.config.unixSocket);
                if (!fs::remove(machine.config.unixSocket))
                {
                    LogMsg(Logger::Error, machine.name,
                           " Unable to remove pre-existing socket :",
                           machine.config.unixSocket);
                    return {};
                }
            }

            // Shell-quote each arg: an empty string (e.g. the -N export name)
            // must become "''" so the shell does not collapse the double space
            // produced by join() and accidentally feed the next token to -N.
            auto toShellArg = [](const std::string& s) -> std::string {
                return s.empty() ? "''" : s;
            };
            auto rawArgs = Configuration::MountPoint::toArgs(machine.config);
            std::vector<std::string> shellArgs;
            shellArgs.reserve(rawArgs.size());
            for (const auto& a : rawArgs)
                shellArgs.push_back(toShellArg(a));
            std::string nbd_client =
                "/usr/sbin/nbd-client " +
                boost::algorithm::join(shellArgs, " ");

            std::vector<std::string> args = {
                // Listen for client on this unix socket...
                "--unix",
                machine.config.unixSocket,

                // ... then connect nbd-client to served image
                "--run",
                nbd_client,

#if VM_VERBOSE_NBDKIT_LOGS
                "--verbose", // swarm of debug logs - only for brave souls
#endif
            };

            if (!machine.target->rw)
            {
                args.push_back("--readonly");
            }

            // Insert extra params
            args.insert(args.end(), params.begin(), params.end());

            if (!process->spawn(
                    args, [&machine = machine, secret = std::move(secret)](
                              int exitCode, bool isReady, bool authFailure,
                              bool certFailure, std::string nbdLinkLossLine,
                              std::string childErrorLine) {
                        machine.completeChildProcess(
                            exitCode, isReady, authFailure, certFailure,
                            std::move(nbdLinkLossLine),
                            std::move(childErrorLine));
                    }))
            {
                LogMsg(Logger::Error, machine.name,
                       " Failed to spawn Process for: ", machine.name);
                return {};
            }

            return process;
        }

        static std::shared_ptr<Process>
            spawnNbdKit(MountPointStateMachine& machine, const fs::path& file)
        {
            return spawnNbdKit(machine, {},
                               {// Use file plugin ...
                                "file",
                                // ... to mount file at this location
                                "file=" + file.string()});
        }

        static std::shared_ptr<Process>
        spawnNbdKit(MountPointStateMachine& machine, const int fd)
        {
            return spawnNbdKit(machine, {},
                            {// Use file plugin ...
                                "file",
                                // ... file descriptor at this location
                                "fd=" + std::to_string(fd)});
        }

        static std::shared_ptr<Process>
            spawnNbdKit(MountPointStateMachine& machine, const std::string& url)
        {
            std::unique_ptr<utils::VolatileFile> secret;

            const bool verify = machine.verifyCertificate;
            if (!verify)
            {
                LogMsg(Logger::Warning, machine.name,
                       " TLS certificate verification disabled for HTTPS mount."
                       " Only use this for servers with self-signed certificates"
                       " whose CA is not in the BMC trust store.");
            }

            std::vector<std::string> params = {
                // Use curl plugin ...
                "curl",
                // Artifactory download URLs often redirect. Follow them, but
                // do not allow a redirect to leave HTTPS.
                "followlocation=true",
                "protocols=https",
                // Honor the per-mount VerifyCertificate flag.  When true,
                // both peer and host verification are on (curl's secure
                // default).  When false, verification is disabled — only
                // acceptable for self-signed / air-gapped servers whose CA
                // cannot be installed in the BMC trust store.
                std::string("sslverify=") + (verify ? "true" : "false"),
                // ... to mount http resource at url
                "url=" + url};

            if (verify)
            {
                // Use CA certs installed via the Redfish Truststore API
                // (POST /redfish/v1/Managers/{}/Truststore/Certificates/).
                // phosphor-certificate-manager stores them as OpenSSL
                // hash-named files in this directory; capath= uses
                // CURLOPT_CAPATH which expects exactly that layout.
                params.insert(params.end() - 1,
                              "capath=/etc/ssl/certs/authority");
            }

            // Authenticate if needed. A username means HTTP Basic. An empty
            // username with a password is an Artifactory bearer token sent in
            // the Redfish Password field. The token is written to a 0600 file
            // and a header-script cats that file, so it never appears in
            // nbdkit's argv. Requires nbdkit >= 1.26 (header-script,
            // followlocation).
            if (machine.target->credentials)
            {
                const std::string& user = machine.target->credentials->user();
                const std::string& pass =
                    machine.target->credentials->password();
                if (user.empty() && !pass.empty())
                {
                    LogMsg(Logger::Info, machine.name,
                           " HTTPS mount using bearer token");
                    std::string header = "Authorization: Bearer ";
                    header += pass;
                    header.push_back('\n');
                    auto* raw = new utils::CredentialsProvider::Buffer(
                        header.begin(), header.end());
                    utils::secureCleanup(header);
                    secret = std::make_unique<utils::VolatileFile>(
                        utils::CredentialsProvider::SecureBuffer{raw});
                    params.push_back("header-script=cat '" + secret->path() +
                                     "'");
                }
                else if (!user.empty())
                {
                    // Pack password into buffer
                    utils::CredentialsProvider::SecureBuffer buff =
                        machine.target->credentials->pack(
                            [](const std::string& /*user*/,
                               const std::string& password,
                               std::vector<char>& dest) {
                                std::copy(password.begin(), password.end(),
                                          std::back_inserter(dest));
                            });

                    // Prepare file to provide the password with
                    secret =
                        std::make_unique<utils::VolatileFile>(std::move(buff));

                    params.push_back("user=" + user);
                    params.push_back("password=+" + secret->path());
                }
            }

            return spawnNbdKit(machine, std::move(secret), params);
        }

        static bool getImagePathFromUrl(const std::string& urlScheme,
                                        const std::string& imageUrl,
                                        std::string* imagePath)
        {
            if (utils::matchesUrlScheme(urlScheme, imageUrl))
            {
                if (imagePath != nullptr)
                {
                    *imagePath = imageUrl.substr(urlScheme.size() - 1);
                    return true;
                }
                else
                {
                    LogMsg(Logger::Error, "Invalid parameter provied");
                    return false;
                }
            }
            else
            {
                LogMsg(Logger::Error, "Provided url does not match scheme:", urlScheme);
                return false;
            }
        }

        bool getImagePathFromHttpsUrl(const std::string& imageUrl,
                                      std::string* imagePath)
        {
            return getImagePathFromUrl("https://", imageUrl, imagePath);
        }

        bool getImagePathFromCifsUrl(const std::string& imageUrl,
                                     std::string* imagePath)
        {
            return getImagePathFromUrl("smb://", imageUrl, imagePath);
        }

        // Static so startup replay can resolve the same path the mount opens.
        static bool getImagePathFromFileUrl(const std::string& imageUrl,
                                            std::string* imagePath)
        {
            return getImagePathFromUrl("file://", imageUrl, imagePath);
        }

        fs::path getImagePath(const std::string& imageUrl)
        {
            std::string imagePath;

            if (getImagePathFromHttpsUrl(imageUrl, &imagePath))
            {
                return fs::path(imagePath);
            }
            else if (getImagePathFromCifsUrl(imageUrl, &imagePath))
            {
                return fs::path(imagePath);
            }
            else if (getImagePathFromFileUrl(imageUrl, &imagePath))
            {
                return fs::path(imagePath);
            }
            else
            {
                LogMsg(Logger::Error, "Unrecognized url's scheme encountered");
                return fs::path("");
            }
        }

        bool isLocalMountPointAllowed(const ActivatingState& state,const std::string& filePath) const
        {
            for (const auto& allowedMountPoint : state.machine.config.allowedLocalMountPoints)
            {
                if (filePath.starts_with(allowedMountPoint))
                {
                    return true;
                }
            }
            LogMsg(Logger::Error, state.machine.name,
                " Mount point not allowed: ", filePath);
            return false;
        }
    };

    struct UdevStateChangeEvent : public BasicEvent
    {
        UdevStateChangeEvent(const StateChange& devState) :
            BasicEvent(__FUNCTION__), devState{devState}
        {}
        State operator()(const WaitingForGadgetState& state)
        {
            if (devState == StateChange::inserted)
            {
                const auto [isCdrom, source] =
                    MountPointStateMachine::mediaType(state.machine);
                LogMsg(Logger::Info, state.machine.name, " Media type: ",
                       isCdrom ? "CD-ROM" : "disk", " (", source, ")");
                int32_t ret = UsbGadget::configure(
                    state.machine.name, state.machine.config.nbdDevice,
                    devState,
                    state.machine.target ? state.machine.target->rw : false,
                    isCdrom);
                if (ret == 0)
                {
                    // send an event
                    auto dbusObjectPath = state.machine.getObjectPath() + state.machine.name;
                    sendEvent(state.machine.bus, MESSAGE_TYPE::RESOURCE_CREATED,
                            Entry::Level::Informational, std::vector<std::string>{}, dbusObjectPath);
                    return ActiveState(state);
                }
                return ReadyState(state, std::errc::device_or_resource_busy,
                                  "Unable to configure gadget");
            }
            // Keep waiting rather than failing the mount. A "removed" is
            // expected here: registration pokes a synthetic "change" uevent via
            // forceUdevChange(), and DeviceMonitor reads the device size when it
            // drains that event, not when it was queued. Drained before
            // nbd-client attaches, the size still reads 0 and the event arrives
            // as "removed" on a slot that is mid-activation. Failing on it also
            // left the backing process running, orphaning an nbd-client that
            // claimed the device and collided with the retry.
            //
            // A process that really died still unwinds us to Ready via
            // SubprocessStoppedEvent, so this cannot wait forever.
            LogMsg(Logger::Info, state.machine.name,
                   " Ignoring unexpected udev event while waiting for gadget: ",
                   static_cast<int>(devState));
            return state;
        }

        State operator()(const ReadyState& state)
        {
            if (devState == StateChange::removed)
            {
                LogMsg(Logger::Debug, state.machine.name,
                       " This is acceptable since udev notification is often "
                       "after process is being killed");
            }
            return state;
        }

        State operator()(const WaitingForProcessEndState& state)
        {
            // During unmount we tear down the gadget before the served
            // process has fully exited, so the "removed" udev notification
            // is expected to arrive while we are already waiting for the
            // process to end. Treat only that as a no-op; any other event
            // in this state is genuinely unexpected and must still raise the
            // transition-error diagnostic.
            if (devState == StateChange::removed)
            {
                LogMsg(Logger::Debug, state.machine.name,
                       " Gadget removal udev event received during teardown; "
                       "expected while waiting for process to end");
                return state;
            }
            transitionError(eventName, state);
            return state;
        }

        State operator()(const ActiveState& state)
        {
            // A "removed" udev event can race ahead of the explicit unmount
            // path (e.g. the served process drops the device). That is the
            // normal precursor to teardown; any other event while active is
            // unexpected and must still raise the transition-error
            // diagnostic.
            if (devState == StateChange::removed)
            {
                LogMsg(Logger::Debug, state.machine.name,
                       " Gadget removal udev event received while active; "
                       "expected ahead of teardown");
                return state;
            }
            transitionError(eventName, state);
            return state;
        }

        template <typename AnyState>
        State operator()(const AnyState& state)
        {
            LogMsg(Logger::Info, name,
                   " Udev State: ", static_cast<int>(devState));
            LogMsg(Logger::Critical, name,
                   " If you receiving this error, this means "
                   "your FSM is broken. Rethink!");
            return state;
        }
        StateChange devState;
    };

    // Helper functions

    // Resolves the media type the USB gadget should advertise, and where the
    // answer came from. The image contents are authoritative; the mount URL
    // is only a fallback for when the image cannot be read at all, since an
    // extension claims what an image is rather than being what it is.
    static std::pair<bool, const char*>
        mediaType(const MountPointStateMachine& machine)
    {
        if (const auto detected =
                utils::isIso9660(machine.config.nbdDevice.to_path()))
        {
            return {*detected, "detected"};
        }
        if (machine.target)
        {
            return {utils::hasIsoExtension(machine.target->imgUrl),
                    "from URL"};
        }
        return {false, "image unreadable"};
    }

    bool removeUsbGadget(const BasicState& state)
    {
        int32_t ret = UsbGadget::configure(state.machine.name,
                                           state.machine.config.nbdDevice,
                                           StateChange::removed);
        if (ret != 0)
        {
            // This shouldn't ever happen, perhaps best is to restart app
            LogMsg(Logger::Critical, name, " Some serious failrue happen!");
            return false;
        }
        return true;
    }
    // Logs the kernel NBD fault and the child error at Error, then returns
    // the one-line reason. A requested unmount waits in
    // WaitingForProcessEndState and does not come through here.
    std::string lostNbdConnectionSummary(const char* when)
    {
        const int timeoutSec = config.effectiveTimeoutSec();
        const std::string nbdPath = config.nbdDevice.to_path().string();
        const std::string nbdName = config.nbdDevice.to_string();
        const KernelNbdFaultReport faults = std::move(kernelFaults);
        kernelFaults = {};

        bool kernelTimeout = false;
        bool kernelClosed = false;
        if (!faults.opened)
        {
            LogMsg(Logger::Error, name, " Could not read the kernel log (",
                   std::strerror(faults.openErrno),
                   "); NBD socket-shutdown text was not copied.");
        }
        else if (faults.lines.empty())
        {
            LogMsg(Logger::Error, name,
                   " Kernel log has no NBD socket-shutdown line for ", nbdName,
                   ".");
        }
        else
        {
            for (const auto& line : faults.lines)
            {
                if (line.find("Connection timed out") != std::string::npos)
                {
                    kernelTimeout = true;
                }
                if (line.find("Dead connection") != std::string::npos ||
                    line.find("shutting down sockets") != std::string::npos ||
                    line.find("Receive control failed") != std::string::npos)
                {
                    kernelClosed = true;
                }
                LogMsg(Logger::Error, name, " Kernel: ", line);
            }
        }

        if (!childErrorLine.empty())
        {
            LogMsg(Logger::Error, name, " Child: ", childErrorLine);
        }
        if (!nbdLinkLossLine.empty() && nbdLinkLossLine != childErrorLine)
        {
            LogMsg(Logger::Error, name, " Child: ", nbdLinkLossLine);
        }

        std::string summary = std::string("NBD connection lost ") + when +
                              " on " + nbdPath + " (nbd-client -t " +
                              std::to_string(timeoutSec) + "s, exit " +
                              std::to_string(exitCode) + ")";
        if (kernelTimeout)
        {
            summary += ": kernel timed out an in-flight NBD request";
        }
        else if (kernelClosed)
        {
            summary += ": kernel closed the NBD socket";
        }
        else if (!nbdLinkLossLine.empty())
        {
            summary += ": ";
            summary += nbdLinkLossLine;
        }
        else if (!childErrorLine.empty())
        {
            summary += ": ";
            summary += childErrorLine;
        }
        return summary;
    }

    void stopProcess(std::weak_ptr<Process> process)
    {
        if (auto ptr = process.lock())
        {
            ptr->stop();
            return;
        }
        LogMsg(Logger::Info, name, " No process to stop");
    }

    MountPointStateMachine(boost::asio::io_context& ioc,
                           DeviceMonitor& devMonitor, const std::string& name,
                           const Configuration::MountPoint& config,
                           std::shared_ptr<sdbusplus::asio::connection>& bus) :
        ioc{ioc},
        name{name}, config{config}, state{InitialState(*this)}, exitCode{-1}, authFailure{false}, certFailure{false}, bus(bus)
    {
        devMonitor.addDevice(config.nbdDevice);
        persistent = config.persistent.value_or(false);
    }

    MountPointStateMachine& operator=(MountPointStateMachine&& machine)
    {
        if (this != &machine)
        {
            state = std::move(machine.state);
            name = std::move(machine.name);
            ioc = machine.ioc;
            config = std::move(machine.config);
            target = std::move(machine.target);
        }
        return *this;
    }

    void emitEvent(BasicEvent&& event)
    {
        std::string stateName = std::visit(
            [](const BasicState& state) { return state.stateName; }, state);

        LogMsg(Logger::Debug, name, " received ", event.eventName, " while in ",
               stateName);

        state = std::visit(event, state);
        std::visit([](BasicState& state) { state.onEnter(); }, state);
    }

    void emitRegisterDBusEvent(
        std::shared_ptr<sdbusplus::asio::object_server> objServer)
    {
        emitEvent(RegisterDbusEvent(bus, objServer));
    }

    void emitMountEvent()
    {
        emitEvent(MountEvent());
    }

    void emitUnmountEvent()
    {
        startupReplayCancelled = true;
        const bool wasActive = std::holds_alternative<ActiveState>(state);
        emitEvent(UnmountEvent());
        // EBUSY leaves the active mount and descriptor intact. Commit the
        // transition before reporting EIO so a retry cannot detach twice.
        if (wasActive)
        {
            UnmountEvent::clearSavedMount(*this);
        }
    }

    void emitActivationStartedEvent()
    {
        emitEvent(ActivationStartedEvent());
    }

    void emitSubprocessStoppedEvent()
    {
        emitEvent(SubprocessStoppedEvent());
    }

    // Record child-process exit. An unexpected drop reads the kernel ring on
    // a worker thread, then posts the state change back here. klogctl copies
    // a bounded tail of the ring; doing that on this single-threaded
    // io_context would stall every other slot until the copy finished.
    // Auth, certificate, and requested-unmount exits do not need that scan
    // and complete inline. LastError is filled only after the worker posts,
    // so the Mount waiter still sees the kernel reason.
    void completeChildProcess(int code, bool /*isReady*/, bool authFailed,
                              bool certFailed, std::string linkLoss,
                              std::string childError)
    {
        LogMsg(Logger::Info, name, " process ended.");
        exitCode = code;
        authFailure = authFailed;
        certFailure = certFailed;
        nbdLinkLossLine = std::move(linkLoss);
        childErrorLine = std::move(childError);

        const bool needKernelFaults =
            !authFailure && !certFailure &&
            (std::get_if<WaitingForGadgetState>(&state) != nullptr ||
             std::get_if<ActiveState>(&state) != nullptr);
        if (!needKernelFaults)
        {
            emitSubprocessStoppedEvent();
            return;
        }

        const std::string nbdName = config.nbdDevice.to_string();
        auto self = shared_from_this();
        std::thread([self, nbdName]() {
            KernelNbdFaultReport faults = readRecentKernelNbdFaults(nbdName);
            boost::asio::post(
                self->ioc.get(), [self, faults = std::move(faults)]() mutable {
                    self->kernelFaults = std::move(faults);
                    self->emitSubprocessStoppedEvent();
                });
        }).detach();
    }

    void emitUdevStateChangeEvent(const NBDDevice& dev, StateChange devState)
    {
        if (config.nbdDevice == dev)
        {
            emitEvent(UdevStateChangeEvent(devState));
        }
        else
        {
            LogMsg(Logger::Debug, name, " Ignoring request.");
        }
    }

    struct Target
    {
        std::string imgUrl;
        bool rw;
        std::optional<fs::path> mountDir;
        std::unique_ptr<utils::CredentialsProvider> credentials;
    };
    std::reference_wrapper<boost::asio::io_context> ioc;
    std::string name;
    Configuration::MountPoint config;

    std::optional<Target> target;
    State state;
    int exitCode;
    bool authFailure;
    bool certFailure;
    std::string nbdLinkLossLine;
    std::string childErrorLine;
    // Filled by the worker started in completeChildProcess before the
    // unexpected-drop transition. Empty for exits that skip that read.
    KernelNbdFaultReport kernelFaults;
    // Reason from the last failed mount. Cleared when a mount starts and
    // when it becomes active. Exposed as the MountPoint LastError property.
    std::string lastError;
    // Defaults to false for backward compatibility: existing deployments that
    // rely on HTTPS without a CA in the BMC trust store will continue to work
    // unchanged.  Callers opt into verification by setting the D-Bus
    // VerifyCertificate property to true before mounting.
    bool verifyCertificate{false};
    // Slot EjectPolicy == "Persistent": eligible file:// and https:// mounts
    // on this slot are kept across BMC reboot. The saved override takes
    // precedence over the image default. Eject does not change it.
    bool persistent{false};
    // Applies only to the one startup replay, never to manual mounts.
    bool startupReplayCancelled{false};
    static constexpr std::string_view ejectPolicyPersistent =
        persistence::ejectPolicyPersistent;
    const std::string proxyObjectPath = "/xyz/openbmc_project/VirtualMedia/Proxy/";
    const std::string legacyObjectPath = "/xyz/openbmc_project/VirtualMedia/Legacy/";
    std::shared_ptr<sdbusplus::asio::connection>& bus;
    std::string getObjectPath() const
    {
        if (config.mode == Configuration::Mode::proxy)
        {
            return proxyObjectPath;
        }
        else
        {
            return legacyObjectPath;
        }
    }
};
