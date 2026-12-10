/*******************************************************************************
 *
 *      File:    DeviceEnrollment.h
 *
 *******************************************************************************
 *
 *      Target product: escDriver_to_MQTT
 *      Purpose: EST enrollment and inventory registration
 *
 *******************************************************************************
 */

#ifndef DEVICE_ENROLLMENT_H
#define DEVICE_ENROLLMENT_H

#include <string>

namespace enrollment {

struct Config {
    std::string host;
    std::string certificateDirectory;
    std::string caFile;
    std::string certificateFile;
    std::string privateKeyFile;
    std::string deviceType;
    std::string equipmentNumber;
    std::string softwareVersion;
    std::string hardwareType;
    std::string barModule;
};

struct Identity {
    std::string deviceId;
    std::string subId;
    std::string caFile;
    std::string certificateFile;
    std::string privateKeyFile;
};

bool PrepareIdentity(const Config& config, Identity& identity);

} // namespace enrollment

#endif // DEVICE_ENROLLMENT_H
