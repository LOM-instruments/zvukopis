#pragma once

// The board's AXP2101 PMIC (I2C, SDA 41 / SCL 42) supplies the e-paper panel
// from its ALDO3 rail. Waveshare's factory firmware switches ALDO3 off after
// every refresh and the PMIC keeps that state while a battery is attached,
// so the rail must be enabled before talking to the display.

// First thing at start-up: starts the I2C bus and takes the clock chip's
// alarm off the PWR key. The chip's interrupt output is wired to the key's
// line, and an alarm left set by another firmware would hold the key down
// from the moment it goes off, for good.
void powerKeyRelease();
// Also sets the charger, switches the codec's rails on and the unused ones
// off, and puts the sensors to sleep
bool boardPowerInit();
void sensorsSleep();
void epdPowerOn();
void epdPowerOff();
// The audio rails, ALDO1 and ALDO2 (the microphone and the codec's analog
// side). On from start-up; the sleep experiment switches them off to see what
// they cost. Only with the codec off (audioAsleep()): it is set up afresh the
// next time it is used. Returns whether both rails are then as asked.
bool audioRailsPower(bool on);

// 0-100, or -1 without a battery. On battery and in the cold this is the
// gauge's reading steadied (see batterySteady in board_power.cpp): a cold
// battery's voltage sags and the gauge, which goes by the voltage, reads low
// though no charge is gone. batteryLow() and batteryEmpty() still go by the
// gauge and the voltage as they are: the sag is real for the power chip.
int batteryPercent();
// What the cable is doing for the battery
enum ChargeState { CHARGE_NONE, CHARGE_CHARGING, CHARGE_FULL, CHARGE_USB_ONLY }; // the last: on USB, and the battery is not being charged (none is there, or it is too warm or too cold)
ChargeState batteryChargeState();
int batteryGaugePercent(); // the gauge's own reading, unsteadied
// The board's temperature in degrees Celsius from its SHTC3 sensor, read at
// most once a minute (the sensor sleeps in between); NAN when it gave none.
// The sensor sits on the board, beside the battery, inside the case.
float boardTemperature();
int batteryMillivolts(); // the battery's voltage as the PMIC measures it; 0 when it can't be read
bool usbPowered();
bool boardPowerReady(); // false when the PMIC did not answer at start-up: battery, USB and the PWR key are then unknown
// One reading: on battery, and under 3.30 V or at 3 % or less by the gauge
bool batteryLow();
// On battery and at the end of it. True only after two readings in a row, at
// least ten seconds apart, so that one odd reading cannot switch the board off.
bool batteryEmpty();
// The PMIC cuts the power; holding PWR or plugging USB in brings the board
// back. On battery this does not return. On USB power it does nothing: the
// board would stay off with the cable in.
void boardPowerOff();

// True once for each 1 s hold of PWR since the last call (it fires while
// still held). Holding on to 10 s restarts the board in hardware.
// Also clears the PMIC's other events (USB plugged in or out).
bool powerKeyPressed();

// Lets a PWR hold, or USB being plugged in or out, wake the chip from light
// sleep (the PMIC's IRQ line, GPIO38)
void powerKeyWakeup(bool enable);
bool powerKeyPending(); // IRQ line low: an event not yet read by powerKeyPressed()
