#pragma once
#include <android/binder_interface_utils.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>
#include <memory>
#include <string>
#include <utility>

#define LOG(level, ...) __android_log_print(ANDROID_LOG_##level, LOG_TAG, __VA_ARGS__)

// Makes a T and registers it as the default instance of its interface.
template <typename T, class... Args>
std::shared_ptr<T> serve(Args&&... args) {
    auto service = ndk::SharedRefBase::make<T>(std::forward<Args>(args)...);
    const std::string name = std::string(T::descriptor) + "/default";
    const int status = AServiceManager_addService(service->asBinder().get(), name.c_str());
    if (status) LOG(ERROR, "%s was not registered: %d", name.c_str(), status);
    return service;
}

void start_health();
void start_radio();
void start_apexservice();
void start_graphics();
void start_power();
void start_netd();
void start_audio();
