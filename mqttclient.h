/*******************************************************************************
 *
 *      File:    mqttclient.h
 *
 *******************************************************************************
 *
 *      Target product: escDriver_to_MQTT
 *      Purpose: Paho MQTT connection and publishing
 *
 *******************************************************************************
 */

#ifndef MQTT_CLIENT_H
#define MQTT_CLIENT_H

#include <memory>
#include <string>

namespace mqtt {
class async_client;
}

class MqttClient
{
public:
    MqttClient();
    ~MqttClient();

    void Configure(
        const std::string& host,
        const std::string& port,
        const std::string& clientId,
        const std::string& caFile,
        const std::string& certificateFile,
        const std::string& privateKeyFile);

    bool Connect();
    void Disconnect();
    bool Publish(const std::string& topic, const std::string& payload);
    bool IsConnected() const;

private:
    std::string connectionUrl_;
    std::string clientId_;
    std::string caFile_;
    std::string certificateFile_;
    std::string privateKeyFile_;
    std::unique_ptr<mqtt::async_client> client_;
};

#endif // MQTT_CLIENT_H
