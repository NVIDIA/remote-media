#pragma once

#include "logger.hpp"
#include "nbd_timeout.hpp"
#include "persistence.hpp"
#include "system.hpp"

#include <algorithm>
#include <boost/container/flat_map.hpp>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

class Configuration
{
  public:
    enum class Mode
    {
        // Proxy mode - works directly from browser and uses JavaScript/HTML5
        // to communicate over Secure WebSockets directly to HTTPS endpoint
        // hosted by bmcweb on BMC
        proxy = 0,

        // Legacy mode - is initiated from browser using Redfish defined
        // VirtualMedia schemas, then BMC process connects to external
        // CIFS/HTTPS image pointed during initialization.
        legacy = 1,
    };

    struct MountPoint
    {
        NBDDevice nbdDevice;
        std::string unixSocket;
        std::string endPointId;
        std::optional<int> timeout;
        std::optional<int> blocksize;
        Mode mode;
        std::vector<std::string> allowedLocalMountPoints;
        // Only a missing override and default permit legacy migration.
        // An explicit "" or unsupported value disables replay.
        std::optional<bool> persistent;

        static constexpr int defaultNbdClientTimeoutSec =
            ::defaultNbdClientTimeoutSec;

        int effectiveTimeoutSec() const
        {
            return effectiveNbdClientTimeoutSec(timeout);
        }

        static std::vector<std::string> toArgs(const MountPoint& mp)
        {
            std::vector<std::string> args = {
                "-N", "", "-t", std::to_string(mp.effectiveTimeoutSec()),
                "-u", mp.unixSocket, mp.nbdDevice.to_path(), "-n", "-L"};
            return args;
        }
    };

    const MountPoint* getMountPoint(const std::string& name) const
    {
        const auto mp = mountPoints.find(name);
        if (mp != mountPoints.end())
        {
            return &(mp->second);
        }
        else
        {
            return nullptr;
        }
    }

    bool valid = false;
    boost::container::flat_map<std::string, MountPoint> mountPoints;
    
    Configuration(const std::string& file)
    {
        valid = loadConfiguration(file);
    }

  private:
    bool loadConfiguration(const std::string& file) noexcept
    {
        std::ifstream configFile(file);
        if (!configFile.is_open())
        {
            LogMsg(Logger::Critical, "Could not open configuration file");
            return false;
        }
        try
        {
            auto data = nlohmann::json::parse(configFile, nullptr);
            setupVariables(data);
        }
        catch (nlohmann::json::exception& e)
        {
            LogMsg(Logger::Critical, "Error parsing JSON file");
            return false;
        }
        catch (std::out_of_range& e)
        {
            LogMsg(Logger::Critical, "Error parsing JSON file");
            return false;
        }
        return true;
    }

    bool setupVariables(const nlohmann::json& config)
    {

        for (const auto& item : config.items())
        {
            if (item.key() == "MountPoints")
            {
                for (const auto& mountpoint : item.value().items())
                {
                    MountPoint mp;
                    const auto nbdDeviceIter =
                        mountpoint.value().find("NBDDevice");
                    if (nbdDeviceIter != mountpoint.value().cend())
                    {
                        const std::string* value =
                            nbdDeviceIter->get_ptr<const std::string*>();
                        if (value)
                        {
                            mp.nbdDevice = NBDDevice(value->c_str());
                            if (!mp.nbdDevice)
                            {
                                LogMsg(Logger::Error,
                                       "NBDDevice unrecognized.");
                                continue;
                            }
                        }
                        else
                        {
                            LogMsg(Logger::Error,
                                   "NBDDevice required, not set");
                            continue;
                        }
                    };
                    const auto unixSocketIter =
                        mountpoint.value().find("UnixSocket");
                    if (unixSocketIter != mountpoint.value().cend())
                    {
                        const std::string* value =
                            unixSocketIter->get_ptr<const std::string*>();
                        if (value)
                        {
                            mp.unixSocket = *value;
                        }
                        else
                        {
                            LogMsg(Logger::Error,
                                   "UnixSocket required, not set");
                            continue;
                        }
                    }
                    const auto endPointIdIter =
                        mountpoint.value().find("EndpointId");
                    if (endPointIdIter != mountpoint.value().cend())
                    {
                        const std::string* value =
                            endPointIdIter->get_ptr<const std::string*>();
                        if (value)
                        {
                            mp.endPointId = *value;
                        }
                        else
                        {
                            LogMsg(Logger::Info,
                                   "EndpointId required, not set");
                            continue;
                        }
                    }
                    const auto timeoutIter = mountpoint.value().find("Timeout");
                    if (timeoutIter != mountpoint.value().cend())
                    {
                        const uint64_t* value =
                            timeoutIter->get_ptr<const uint64_t*>();
                        if (value)
                        {
                            mp.timeout = *value;
                        }
                        else
                        {
                            LogMsg(Logger::Info,
                                   "Timeout not set, use default");
                        }
                    }
                    const auto blocksizeIter =
                        mountpoint.value().find("BlockSize");
                    if (blocksizeIter != mountpoint.value().cend())
                    {
                        const uint64_t* value =
                            blocksizeIter->get_ptr<const uint64_t*>();
                        if (value)
                        {
                            mp.blocksize = *value;
                        }
                        else
                        {
                            LogMsg(Logger::Info,
                                   "BlockSize not set, use default");
                        }
                    }
                    const auto modeIter = mountpoint.value().find("Mode");
                    if (modeIter != mountpoint.value().cend())
                    {
                        const uint64_t* value =
                            modeIter->get_ptr<const uint64_t*>();
                        if (value)
                        {
                            if (*value == 0)
                            {
                                mp.mode = Configuration::Mode::proxy;
                            }
                            else if (*value == 1)
                            {
                                mp.mode = Configuration::Mode::legacy;
                            }
                            else
                            {
                                LogMsg(Logger::Error,
                                       "Incorrect Mode, skip this mount point");
                                continue;
                            }
                        }
                        else
                        {
                            LogMsg(Logger::Error,
                                   "Mode not set, skip this mount point");
                            continue;
                        }
                    }
                    else
                    {
                        LogMsg(Logger::Error,
                               "Mode does not exist, skip this mount point");
                        continue;
                    }

                    const auto allowedLocalMountPointIter =
                    mountpoint.value().find("AllowedLocalMountPoints");

                    if (allowedLocalMountPointIter != mountpoint.value().cend())
                    {
                        if (allowedLocalMountPointIter->is_array())
                        {
                            for (const auto& path : *allowedLocalMountPointIter)
                            {
                                const std::string* value = path.get_ptr<const std::string*>();
                                if (value)
                                {
                                    updateAllowedLocalMountPoints(mp, *value);
                                }
                            }
                        }
                        else if (allowedLocalMountPointIter->is_string())
                        {
                            const std::string* value =
                                allowedLocalMountPointIter->get_ptr<const std::string*>();
                            if (value)
                            {
                                updateAllowedLocalMountPoints(mp, *value);
                            }
                        }
                    }

                    mp.persistent = persistence::loadEjectPolicy(
                        mountpoint.key(), mountpoint.value());
                    mountPoints[mountpoint.key()] = std::move(mp);
                }
            }
        }
        return true;
    }
    void updateAllowedLocalMountPoints(MountPoint& mp,const std::string& path)
    {
        if (path.back() != fs::path::preferred_separator)
        {
            //add a trailing slash to the path
            std::string normalizedPath = path;
            normalizedPath += fs::path::preferred_separator;
            mp.allowedLocalMountPoints.push_back(normalizedPath);
        }
        else
        {
            mp.allowedLocalMountPoints.push_back(path);
        }
        
        
    }
};
