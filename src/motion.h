#pragma once

// The board's motion sensor (QMI8658, on the I2C bus of the power chip and
// the codec), used for one thing: the device's tilt while a moment plays, as
// a speed control (tilt.h). It sleeps unless motionRun(true).

void motionInit();       // after boardPowerInit(), which finds the sensor and puts it to sleep
bool motionAvailable();  // the sensor answered at start-up
void motionRun(bool on); // awake and followed, or asleep
void motionZero();       // the tilt counts from how the device is held now
// Degrees turned since motionZero(), to the right positive; 0 until the
// sensor has given its first readings
float motionTilt();
// The same around the other axis across the board: forward positive
float motionLean();
// One line for the serial console: the raw readings, the angle and the learnt creep
void motionPrint();
