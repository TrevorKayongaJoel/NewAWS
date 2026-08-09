#include "LORA.h"
#include <Arduino.h>
#include <HardwareSerial.h>
#include "esp_task_wdt.h"
#define RX 14
#define TX 15
HardwareSerial SerialL = Serial1; // Assuming Serial1 is used for LoRa
Lora::Lora() {}
void Lora::setupLora() {
    // Initialize LoRa module here
    SerialL.begin(9600,SERIAL_8N1, RX, TX); // Set baud rate for LoRa module
 if(SerialL) {
        Serial.println("LoRa module serial initialized.");
    } else {
        Serial.println("Failed to initialize LoRa module serial.");
    }
}

bool Lora::sendData(const String& command, int timeout) {
    Serial.print("Sending: ");
    Serial.println(command);

    // Clear buffer
    while(SerialL.available()) SerialL.read();

    // Send Command
    SerialL.println(command);

    // Wait for response. The full timeout is always spent so the module has room to
    // finish a multi-line reply; we only record whether it said anything at all.
    bool gotResponse = false;
    unsigned long start = millis();
    while (millis() - start < (unsigned long)timeout) {
        while (SerialL.available()) {
            char c = SerialL.read();
            Serial.write(c);
            gotResponse = true;
        }
        delay(1); // Feed the watchdog
        esp_task_wdt_reset();
    }
    Serial.println("\n-----------------------");
    return gotResponse;
}