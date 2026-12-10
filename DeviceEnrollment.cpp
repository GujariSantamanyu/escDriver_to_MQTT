/*******************************************************************************
 *
 *      File:    DeviceEnrollment.cpp
 *
 *******************************************************************************
 *
 *      Target product: escDriver_to_MQTT
 *      Purpose: EST enrollment and inventory registration
 *
 *******************************************************************************
 */

#include "DeviceEnrollment.h"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>
#include <boost/json/src.hpp>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/pkcs7.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include <unistd.h>

namespace enrollment {
namespace {

using boost::asio::ip::tcp;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = boost::asio::ssl;

struct HttpResponse {
    unsigned status;
    std::string body;
};

std::string EnvironmentValue(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

bool FileExists(const std::string& path)
{
    struct stat attributes;
    return stat(path.c_str(), &attributes) == 0;
}

bool CreateDirectories(const std::string& path)
{
    if (path.empty() || path[0] != '/')
        return false;

    std::string current;
    std::stringstream parts(path);
    std::string part;
    while (std::getline(parts, part, '/')) {
        if (part.empty())
            continue;

        current += "/" + part;
        if (mkdir(current.c_str(), 0755) == 0)
            continue;
        if (errno == EEXIST && FileExists(current))
            continue;

        std::cerr << "[Enrollment] ERROR: Cannot create " << current
                  << ": " << std::strerror(errno) << std::endl;
        return false;
    }
    return true;
}

bool CreateParentDirectory(const std::string& path)
{
    const size_t separator = path.find_last_of('/');
    return separator != std::string::npos &&
           CreateDirectories(path.substr(0, separator));
}

bool WriteFile(
    const std::string& path,
    const std::string& contents,
    mode_t mode = 0644)
{
    std::ofstream output(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!output) {
        std::cerr << "[Enrollment] ERROR: Cannot write " << path << std::endl;
        return false;
    }
    output << contents;
    output.close();
    if (!output) {
        std::cerr << "[Enrollment] ERROR: Failed while writing " << path
                  << std::endl;
        return false;
    }
    if (chmod(path.c_str(), mode) != 0) {
        std::cerr << "[Enrollment] ERROR: Cannot set permissions on " << path
                  << ": " << std::strerror(errno) << std::endl;
        return false;
    }
    return true;
}

bool ReadFile(const std::string& path, std::string& contents)
{
    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input) {
        return false;
    }
    contents.assign(
        std::istreambuf_iterator<char>(input),
        std::istreambuf_iterator<char>());
    return input.good() || input.eof();
}

bool SendHttpRequest(
    const Config& config,
    const std::string& port,
    http::verb method,
    const std::string& target,
    const std::string& payload,
    const std::vector<std::pair<std::string, std::string>>& extraHeaders,
    ssl::context* tlsContext,
    HttpResponse& response)
{
    try {
        boost::asio::io_context io;
        tcp::resolver resolver(io);
        const tcp::resolver::results_type endpoints =
            resolver.resolve(config.host, port);

        http::request<http::string_body> request{method, target, 11};
        request.set(http::field::host, config.host);
        request.set(http::field::user_agent, "escDriver_to_MQTT");
        if (!payload.empty())
            request.body() = payload;
        for (const auto& header : extraHeaders)
            request.set(header.first, header.second);
        request.prepare_payload();

        http::response<http::string_body> beastResponse;
        beast::flat_buffer buffer;

        if (tlsContext != nullptr) {
            ssl::stream<tcp::socket> stream(io, *tlsContext);
            SSL_set_tlsext_host_name(stream.native_handle(), config.host.c_str());
            boost::asio::connect(stream.next_layer(), endpoints);
            stream.handshake(ssl::stream_base::client);
            stream.lowest_layer().set_option(tcp::no_delay(true));
            http::write(stream, request);
            http::read(stream, buffer, beastResponse);
        } else {
            beast::tcp_stream stream(io);
            stream.expires_after(std::chrono::seconds(30));
            stream.connect(endpoints);
            http::write(stream, request);
            http::read(stream, buffer, beastResponse);
        }

        response.status = beastResponse.result_int();
        response.body = beastResponse.body();
        return true;
    } catch (const std::exception& error) {
        std::cerr << "[Enrollment] HTTP request failed: " << error.what()
                  << std::endl;
        return false;
    }
}

bool DecodeBase64(const std::string& input, std::vector<unsigned char>& output)
{
    std::string encoded;
    encoded.reserve(input.size());
    for (unsigned char value : input) {
        if (value != ' ' && value != '\t' && value != '\r' && value != '\n')
            encoded.push_back(static_cast<char>(value));
    }
    if (encoded.empty() || encoded.size() % 4 != 0)
        return false;

    output.resize(encoded.size() * 3 / 4);
    const int decodedLength = EVP_DecodeBlock(
        output.data(),
        reinterpret_cast<const unsigned char*>(encoded.data()),
        static_cast<int>(encoded.size()));
    if (decodedLength < 0)
        return false;

    size_t padding = 0;
    if (encoded.back() == '=')
        ++padding;
    if (encoded.size() > 1 && encoded[encoded.size() - 2] == '=')
        ++padding;
    output.resize(static_cast<size_t>(decodedLength) - padding);
    return true;
}

bool SavePkcs7Certificates(const std::string& encoded, const std::string& path)
{
    std::vector<unsigned char> der;
    if (!DecodeBase64(encoded, der)) {
        std::cerr << "[Enrollment] ERROR: Invalid base64 PKCS#7 response"
                  << std::endl;
        return false;
    }

    const unsigned char* derPointer = der.data();
    std::unique_ptr<PKCS7, decltype(&PKCS7_free)> pkcs7(
        d2i_PKCS7(nullptr, &derPointer, static_cast<long>(der.size())),
        PKCS7_free);
    if (!pkcs7) {
        std::cerr << "[Enrollment] ERROR: Invalid PKCS#7 certificate response"
                  << std::endl;
        return false;
    }

    STACK_OF(X509)* certificates = nullptr;
    if (PKCS7_type_is_signed(pkcs7.get()))
        certificates = pkcs7->d.sign->cert;
    else if (PKCS7_type_is_signedAndEnveloped(pkcs7.get()))
        certificates = pkcs7->d.signed_and_enveloped->cert;

    if (certificates == nullptr || sk_X509_num(certificates) == 0) {
        std::cerr << "[Enrollment] ERROR: PKCS#7 response contains no certificates"
                  << std::endl;
        return false;
    }

    BIO* bio = BIO_new_file(path.c_str(), "w");
    if (bio == nullptr) {
        std::cerr << "[Enrollment] ERROR: Cannot create " << path << std::endl;
        return false;
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> output(bio, BIO_free);

    bool ok = true;
    for (int index = 0; index < sk_X509_num(certificates); ++index)
        ok = PEM_write_bio_X509(output.get(), sk_X509_value(certificates, index)) &&
             ok;

    if (!ok || BIO_flush(output.get()) != 1) {
        std::cerr << "[Enrollment] ERROR: Failed writing certificate PEM to "
                  << path << std::endl;
        return false;
    }
    return chmod(path.c_str(), 0644) == 0;
}

bool CertificateIsValid(const Identity& identity)
{
    std::unique_ptr<FILE, decltype(&fclose)> caFile(
        fopen(identity.caFile.c_str(), "r"), fclose);
    std::unique_ptr<FILE, decltype(&fclose)> certificateFile(
        fopen(identity.certificateFile.c_str(), "r"), fclose);
    if (!caFile || !certificateFile)
        return false;

    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        PEM_read_X509(certificateFile.get(), nullptr, nullptr, nullptr), X509_free);
    std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store(
        X509_STORE_new(), X509_STORE_free);
    if (!certificate || !store)
        return false;

    while (X509* ca = PEM_read_X509(caFile.get(), nullptr, nullptr, nullptr))
        X509_STORE_add_cert(store.get(), ca), X509_free(ca);

    std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(
        X509_STORE_CTX_new(), X509_STORE_CTX_free);
    if (!context ||
        X509_STORE_CTX_init(
            context.get(), store.get(), certificate.get(), nullptr) != 1)
        return false;

    return X509_verify_cert(context.get()) == 1;
}

bool GeneratePrivateKeyAndCsr(
    const Identity& identity,
    const std::string& deviceId,
    std::string& csr)
{
    std::unique_ptr<BIGNUM, decltype(&BN_free)> exponent(BN_new(), BN_free);
    std::unique_ptr<RSA, decltype(&RSA_free)> rsa(RSA_new(), RSA_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> privateKey(
        EVP_PKEY_new(), EVP_PKEY_free);
    std::unique_ptr<X509_REQ, decltype(&X509_REQ_free)> request(
        X509_REQ_new(), X509_REQ_free);
    if (!exponent || !rsa || !privateKey || !request ||
        BN_set_word(exponent.get(), RSA_F4) != 1 ||
        RSA_generate_key_ex(rsa.get(), 2048, exponent.get(), nullptr) != 1 ||
        EVP_PKEY_assign_RSA(privateKey.get(), rsa.release()) != 1) {
        std::cerr << "[Enrollment] ERROR: Cannot generate private key"
                  << std::endl;
        return false;
    }

    X509_NAME* subject = X509_REQ_get_subject_name(request.get());
    if (X509_NAME_add_entry_by_txt(
            subject, "O", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>("KONE"), -1, -1, 0) != 1 ||
        X509_NAME_add_entry_by_txt(
            subject, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(deviceId.c_str()),
            static_cast<int>(deviceId.size()), -1, 0) != 1 ||
        X509_REQ_set_pubkey(request.get(), privateKey.get()) != 1 ||
        X509_REQ_sign(request.get(), privateKey.get(), EVP_sha256()) <= 0) {
        std::cerr << "[Enrollment] ERROR: Cannot generate certificate request"
                  << std::endl;
        return false;
    }

    FILE* keyFile = fopen(identity.privateKeyFile.c_str(), "w");
    if (keyFile == nullptr ||
        PEM_write_PrivateKey(
            keyFile, privateKey.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        if (keyFile != nullptr)
            fclose(keyFile);
        std::cerr << "[Enrollment] ERROR: Cannot write private key "
                  << identity.privateKeyFile << std::endl;
        return false;
    }
    fclose(keyFile);
    chmod(identity.privateKeyFile.c_str(), 0600);

    std::unique_ptr<BIO, decltype(&BIO_free)> csrBio(
        BIO_new(BIO_s_mem()), BIO_free);
    if (!csrBio ||
        PEM_write_bio_X509_REQ(csrBio.get(), request.get()) != 1) {
        std::cerr << "[Enrollment] ERROR: Cannot encode certificate request"
                  << std::endl;
        return false;
    }
    char* data = nullptr;
    const long length = BIO_get_mem_data(csrBio.get(), &data);
    csr.assign(data, static_cast<size_t>(length));
    return true;
}

bool ParseIds(const std::string& json, std::string& deviceId, std::string& subId)
{
    try {
        const boost::json::value value = boost::json::parse(json);
        deviceId = boost::json::value_to<std::string>(value.at("id"));
        subId = boost::json::value_to<std::string>(value.at("sub_id"));
        return !deviceId.empty() && !subId.empty();
    } catch (const std::exception& error) {
        std::cerr << "[Enrollment] Cannot parse device IDs: " << error.what()
                  << std::endl;
        return false;
    }
}

bool ReadSavedIds(
    const std::string& path,
    std::string& deviceId,
    std::string& subId)
{
    std::string contents;
    if (!ReadFile(path, contents))
        return false;
    const size_t separator = contents.find(':');
    if (separator == std::string::npos)
        return false;
    deviceId = contents.substr(0, separator);
    subId = contents.substr(separator + 1);
    return !deviceId.empty() && !subId.empty();
}

bool RequestIds(
    const Config& config,
    std::string& deviceId,
    std::string& subId)
{
    boost::json::object payload;
    payload["type"] = config.deviceType;
    boost::json::object software;
    boost::json::object ids;
    ids["eq"] = config.equipmentNumber;
    software["ids"] = ids;
    payload["sw"] = software;

    HttpResponse response;
    if (!SendHttpRequest(
            config, "80", http::verb::post, "/im/devices",
            boost::json::serialize(payload),
            {{"Content-Type", "application/json"}}, nullptr, response) ||
        response.status != 200) {
        std::cerr << "[Enrollment] Device ID request failed"
                  << (response.status == 0
                          ? ""
                          : " with HTTP status " + std::to_string(response.status))
                  << ": " << response.body << std::endl;
        return false;
    }
    return ParseIds(response.body, deviceId, subId);
}

bool RequestCa(const Config& config, const Identity& identity)
{
    ssl::context context(ssl::context::tls_client);
    context.set_verify_mode(ssl::verify_none);

    HttpResponse response;
    if (!SendHttpRequest(
            config, "443", http::verb::get, "/.well-known/est/cacerts",
            "", {}, &context, response) ||
        response.status != 200) {
        std::cerr << "[Enrollment] CA request failed with HTTP status "
                  << response.status << ": " << response.body << std::endl;
        return false;
    }
    return SavePkcs7Certificates(response.body, identity.caFile);
}

bool EnrollCertificate(
    const Config& config,
    const Identity& identity,
    const std::string& deviceId,
    const std::string& activationCode)
{
    std::string csr;
    if (!GeneratePrivateKeyAndCsr(identity, deviceId, csr))
        return false;

    ssl::context context(ssl::context::tls_client);
    context.set_verify_mode(ssl::verify_peer);
    context.load_verify_file(identity.caFile);

    HttpResponse response;
    const bool sent = SendHttpRequest(
        config, "443", http::verb::post, "/.well-known/est/simpleenroll",
        csr,
        {{"Content-Type", "application/pkcs10"},
         {"X-KONE-EstAuth", activationCode}},
        &context, response);
    if (!sent || response.status != 200) {
        std::cerr << "[Enrollment] EST enrollment failed with HTTP status "
                  << response.status << ": " << response.body << std::endl;
        unlink(identity.privateKeyFile.c_str());
        return false;
    }
    return SavePkcs7Certificates(response.body, identity.certificateFile);
}

bool IsDeviceRegistered(
    const Config& config,
    const Identity& identity,
    const std::string& deviceId)
{
    ssl::context context(ssl::context::tls_client);
    context.set_verify_mode(ssl::verify_peer);
    context.load_verify_file(identity.caFile);
    context.use_certificate_chain_file(identity.certificateFile);
    context.use_private_key_file(
        identity.privateKeyFile, ssl::context::file_format::pem);

    HttpResponse response;
    return SendHttpRequest(
               config, "443", http::verb::get, "/im/devices", "", {},
               &context, response) &&
           response.status == 200 &&
           response.body.find(deviceId) != std::string::npos;
}

bool RegisterDevice(
    const Config& config,
    const Identity& identity,
    const std::string& deviceId,
    const std::string& subId)
{
    boost::json::object root;
    root["version_major"] = 2;
    root["version_minor"] = 0;
    root["type"] = config.deviceType;
    root["id"] = deviceId;
    root["sub_id"] = subId;

    boost::json::object software;
    boost::json::object softwareIds;
    softwareIds["eq"] = config.equipmentNumber;
    software["ids"] = softwareIds;
    boost::json::object version;
    version["sw"] = config.softwareVersion;
    version["filetype"] = "wss.sw.tar";
    software["version"] = version;

    boost::json::object command;
    boost::json::array apply;
    boost::json::object applyOperation;
    applyOperation["command_specifier"] = "sw_update";
    boost::json::array fileTypes;
    fileTypes.push_back("wss.sw.tar");
    applyOperation["filetypes"] = fileTypes;
    apply.push_back(applyOperation);
    boost::json::array reboot;
    boost::json::object rebootOperation;
    rebootOperation["command_specifier"] = "";
    reboot.push_back(rebootOperation);
    command["apply"] = apply;
    command["reboot"] = reboot;
    boost::json::object commands;
    commands["1"] = command;
    boost::json::object dma;
    dma["commands_support"] = commands;
    software["dma"] = dma;
    root["sw"] = software;

    boost::json::object hardware;
    hardware["type"] = config.hardwareType;
    boost::json::object hardwareIds;
    hardwareIds["bar_module"] = config.barModule;
    hardware["ids"] = hardwareIds;
    root["hw"] = hardware;

    ssl::context context(ssl::context::tls_client);
    context.set_verify_mode(ssl::verify_peer);
    context.load_verify_file(identity.caFile);
    context.use_certificate_chain_file(identity.certificateFile);
    context.use_private_key_file(
        identity.privateKeyFile, ssl::context::file_format::pem);

    HttpResponse response;
    if (!SendHttpRequest(
            config, "443", http::verb::post, "/im/devices",
            boost::json::serialize(root),
            {{"Content-Type", "application/json"}},
            &context, response) ||
        response.status != 200) {
        std::cerr << "[Enrollment] Device registration failed with HTTP status "
                  << response.status << ": " << response.body << std::endl;
        return false;
    }
    return true;
}

std::string WaitForActivationCode()
{
    unsigned waitSeconds = 10;
    while (true) {
        std::string activationCode = EnvironmentValue("KONE_ESTAUTH_LOCAL");
        if (activationCode.empty())
            activationCode = EnvironmentValue("KONE_ESTAUTH");
        if (!activationCode.empty())
            return activationCode;

        std::cout << "[Enrollment] Waiting for KONE_ESTAUTH_LOCAL or KONE_ESTAUTH..."
                  << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(waitSeconds));
        waitSeconds = waitSeconds < 60 ? waitSeconds + 10 : 60;
    }
}

} // namespace

bool PrepareIdentity(const Config& config, Identity& identity)
{
    if (config.host.empty() || config.certificateDirectory.empty() ||
        config.deviceType.empty() || config.equipmentNumber.empty()) {
        std::cerr << "[Enrollment] ERROR: Incomplete enrollment configuration"
                  << std::endl;
        return false;
    }
    if (!CreateDirectories(config.certificateDirectory))
        return false;

    identity.caFile = config.caFile.empty()
        ? config.certificateDirectory + "/ca.pem"
        : config.caFile;
    identity.certificateFile = config.certificateFile.empty()
        ? config.certificateDirectory + "/cert.pem"
        : config.certificateFile;
    identity.privateKeyFile = config.privateKeyFile.empty()
        ? config.certificateDirectory + "/key.pem"
        : config.privateKeyFile;
    const std::string deviceIdFile = config.certificateDirectory + "/devid";

    if (!CreateParentDirectory(identity.caFile) ||
        !CreateParentDirectory(identity.certificateFile) ||
        !CreateParentDirectory(identity.privateKeyFile)) {
        std::cerr << "[Enrollment] ERROR: Cannot create certificate file directories"
                  << std::endl;
        return false;
    }

    const bool filesExist =
        FileExists(identity.caFile) &&
        FileExists(identity.certificateFile) &&
        FileExists(identity.privateKeyFile);
    bool enrolled = filesExist && CertificateIsValid(identity);

    if (enrolled)
        std::cout << "[Enrollment] Reusing valid enrolled certificate"
                  << std::endl;

    if (!enrolled) {
        const std::string activationCode = WaitForActivationCode();

        if (!RequestIds(config, identity.deviceId, identity.subId)) {
            std::cerr << "[Enrollment] ERROR: No device ID or sub ID received"
                      << std::endl;
            return false;
        }
        if (!WriteFile(
                deviceIdFile, identity.deviceId + ":" + identity.subId)) {
            return false;
        }
        if (!RequestCa(config, identity))
            return false;
        if (!EnrollCertificate(
                config, identity, identity.deviceId, activationCode)) {
            return false;
        }
        enrolled = CertificateIsValid(identity);
        if (!enrolled) {
            std::cerr << "[Enrollment] ERROR: Enrolled certificate is invalid"
                      << std::endl;
            return false;
        }
        std::cout << "[Enrollment] Device enrolled successfully as "
                  << identity.deviceId << std::endl;
    } else if (!ReadSavedIds(
                   deviceIdFile, identity.deviceId, identity.subId)) {
        std::cerr << "[Enrollment] ERROR: Certificate exists but "
                  << deviceIdFile << " is missing or invalid" << std::endl;
        return false;
    }

    if (!IsDeviceRegistered(config, identity, identity.deviceId)) {
        std::cout << "[Enrollment] Registering device "
                  << identity.deviceId << " in inventory..." << std::endl;
        if (!RegisterDevice(
                config, identity, identity.deviceId, identity.subId))
            return false;
    }

    return true;
}

} // namespace enrollment
