/*******************************************************************************
 *
 *      File:    mqttclient.cpp
 *
 *******************************************************************************
 *
 *      Target product: escDriver_to_MQTT
 *      Purpose: Paho MQTT connection and publishing
 *
 *******************************************************************************
 */

#include "mqttclient.h"
#include <iostream>
#include <mqtt/async_client.h>

MqttClient::MqttClient() { }

MqttClient::~MqttClient()
{
    Disconnect();
}

void MqttClient::Configure(
    const std::string& host,
    const std::string& port,
    const std::string& clientId,
    const std::string& caFile,
    const std::string& certificateFile,
    const std::string& privateKeyFile)
{
    connectionUrl_ = "mqtts://" + host + ":" + port;
    clientId_ = clientId;
    caFile_ = caFile;
    certificateFile_ = certificateFile;
    privateKeyFile_ = privateKeyFile;
}

bool MqttClient::Connect()
{
    if (connectionUrl_.empty() || clientId_.empty() ||
        caFile_.empty() || certificateFile_.empty() || privateKeyFile_.empty()) {
        std::cerr << "[MQTT] ERROR: Incomplete connection configuration" << std::endl;
        return false;
    }

    try {
        client_ = std::make_unique<mqtt::async_client>(connectionUrl_, clientId_);
        mqtt::ssl_options sslOptions;
        sslOptions.set_trust_store(caFile_);
        sslOptions.set_key_store(certificateFile_);
        sslOptions.set_private_key(privateKeyFile_);

        mqtt::connect_options options;
        options.set_keep_alive_interval(10);
        options.set_clean_session(true);
        options.set_ssl(sslOptions);

        client_->connect(options)->wait();
        std::cout << "[MQTT] Connected to " << connectionUrl_ << std::endl;
        return true;
    } catch (const std::exception& error) {
        std::cerr << "[MQTT] Connection failed: " << error.what() << std::endl;
        client_.reset();
        return false;
    }
}

void MqttClient::Disconnect()
{
    if (!client_ || !client_->is_connected())
        return;

    try {
        client_->disconnect()->wait();
    } catch (const std::exception& error) {
        std::cerr << "[MQTT] Disconnect failed: " << error.what() << std::endl;
    }
}

bool MqttClient::Publish(const std::string& topic, const std::string& payload)
{
    if (!IsConnected()) {
        std::cerr << "[MQTT] ERROR: Cannot publish; client is disconnected"
                  << std::endl;
        return false;
    }

    try {
        mqtt::message_ptr message = mqtt::make_message(topic, payload, 0, true);
        client_->publish(message)->wait();
        std::cout << "[MQTT] Published topic: " << topic << std::endl;
        return true;
    } catch (const std::exception& error) {
        std::cerr << "[MQTT] Publish failed: " << error.what() << std::endl;
        return false;
    }
}

bool MqttClient::IsConnected() const
{
    return client_ && client_->is_connected();
}
