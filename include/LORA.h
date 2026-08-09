#pragma once
#include <Arduino.h>
#include <HardwareSerial.h>

class Lora {
public:
    Lora();
    void setupLora();
    // Returns false if the module sent nothing back before the timeout expired.
    bool sendData(const String& data, int timeout = 2000);
private:
    // Add private members if needed
};
