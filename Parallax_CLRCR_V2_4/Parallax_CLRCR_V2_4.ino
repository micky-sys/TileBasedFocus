 /*
 * Title: MovePositionAbsolute
 *
 * Objective:
 *    This example demonstrates control of a ClearPath motor in Step and
 *    Direction mode.
 *

 */

#include "ClearCore.h"
#include <math.h>

// HOST LINK. The capture app (Iron661) historically talked to this board over
// USB (Serial). It can now also reach us through the RS232 collection port
// (Serial0 / COM-0) with the navigation app (Kmopoflight) acting as a bridge:
// Kmopoflight forwards the capture app's commands onto Serial0 and relays our
// replies back over UDP. Serial0 frames on '*', so the bridge appends one to
// every command; handleHostCommand() puts it back for '$...*' commands.
//
// All human/host output goes through `Host`, which always writes to USB and,
// while the last host command arrived on Serial0, ALSO to Serial0. TopoFlight
// (the other possible Serial0 peer) never sends host commands, so it never
// gets this chatter -- it only ever sees the $Done*/$Ready* it already knows.
bool hostOnSerial0 = false;

// USB TX GUARD. libClearCore's UsbManager::SendChar() spins until there is room in
// its 64-byte out buffer, for as long as the host has DTR up. That buffer only
// drains from the TxComplete callback; when the host drops DTR while a transfer is
// in flight (the port is closed under a 40 Hz $ENC stream), CBLineStateChanged
// stops the transfer and deregisters the callback with m_sendActive left set, so
// nothing ever pumps again. The next Host.print after the host reconnects fills the
// 64 bytes and then blocks loop() for good: no triggers, no commands, no $ENC
// (bench 2026-11-25: board enumerated, dead silent, power-cycle to recover; the
// "wedges after N pulses" of HANDOFF sec.25.4 fits the same shape). The sketch
// cannot clear the flag (private), so it bounds the wait instead: once the buffer
// has stayed full for USB_TX_STALL_MS -- a healthy full buffer frees within one
// 1 ms IN poll -- USB output is dropped until the buffer drains on its own. A mute
// board that still triggers, moves and takes $M0* beats a dead one, and the
// mute state is the diagnosis: power-cycle the PCB.
const uint32_t USB_TX_STALL_MS = 5;
bool usbTxStalled = false;

static void usbWrite(uint8_t c) {
  if (usbTxStalled) {
    // Drop through the end of the current line, and only resume once there is room
    // again: resuming mid-line could splice the head of one $ENC onto the tail of a
    // later one into a syntactically valid, wrong count.
    if (c == '\n' && Serial.availableForWrite() > 0) { usbTxStalled = false; }
    return;
  }
  if (Serial.availableForWrite() == 0) {
    uint32_t t0 = millis();
    while (Serial.availableForWrite() == 0) {
      if (millis() - t0 > USB_TX_STALL_MS) { usbTxStalled = true; return; }
    }
  }
  Serial.write(c);
}

class TeePrint : public Print {
 public:
  size_t write(uint8_t c) override {
    usbWrite(c);
    if (hostOnSerial0) { Serial0.write(c); }
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    for (size_t i = 0; i < n; i++) { usbWrite(buf[i]); }  // byte-wise: Serial.write(buf,n) blocks inside
    if (hostOnSerial0) { Serial0.write(buf, n); }
    return n;
  }
};
TeePrint Host;

#define motor0 ConnectorM0  //Vertical camera motor
#define motor1 ConnectorM1  //Oblique camera motor

// Select the baud rate to match the target serial device, declare COM-0 to not be a TTL input, but an RS232 port
#define baudRate 115200


#define TrigInterrupt DI6  //Input signal from IP2, "PLX trigger", 3.3V
#define camTrigPin IO1  //Output to cameras. Comes out both as 3.3V and 24V to two different pins on the camera connector (IN1 and IN2)
#define eventPin IO0 //Output to GNSS, "MID_EXP", 3.3V
#define HB1Select IO3  //H-bridge selection pin 1, for focus mechanisms
#define HB2Select IO2 //H-bridge selection pin 2
#define focusMotorPin ConnectorIO5  //H-bridge output for focus motor
#define encoderPort ConnectorCOM1  //AMT203S absolute encoder (SPI master) on the focus-motor shaft. COM-0 is the RS232 collection link; COM-1 was free.

// Encoder chip-select: COM-1's own SS pin, routed THROUGH the camera-selection
// relay on the PCB so the relay picks which encoder receives a CS that the
// ClearCore still toggles per byte (see encoderTransfer). Nothing to configure
// here -- SS is part of encoderPort, at the same logic level as MISO/MOSI/SCK.

// AMT20-series (AMT203S) SPI protocol -- see the Same Sky AMT20 datasheet. 12-bit
// absolute (0..4095), SPI mode 0, data rate <= 1 MHz, and the CS line MUST be
// released after EVERY byte. Command: send rd_pos, clock nop bytes while the
// encoder replies with the 0xA5 wait byte, then it echoes rd_pos and the next two
// bytes are MSB (low 4 bits valid) + LSB of the position.
const uint8_t ENC_NOP = 0x00;      // no-op / wait byte
const uint8_t ENC_RD_POS = 0x10;   // read-position command (also its echo)
const int ENC_SPI_HZ = 500000;     // 500 kHz -- comfortably under the 1 MHz max
const int ENC_ECHO_TRIES = 20;     // max nop reads waiting for the rd_pos echo
const int ENC_READ_FAILED = -1;    // sentinel the host treats as "encoder absent"
// Raw reads allowed while looking for two that agree; see readEncoderPosition.
// 4 gives three chances to find a matching pair, which covers the observed
// worst case of two consecutive corrupted samples after a switch.
const int ENC_AGREE_TRIES = 4;
// Two raw reads "agree" when they are within this many counts (mod 4096) of
// each other. The corruption this guards against (MSB byte dropped after a
// relay switch) moves a reading by a multiple of 256, so 128 still catches every
// case of it, while a shaft turning at full S3 speed (~85 c/ms) moves ~15 c
// between the two samples and passes. Exact equality did not: it failed every
// read taken while the motor turned, at any strength (2026-11-24).
const int ENC_AGREE_TOL = 128;

// THREE ENCODERS, ONE BUS. MISO/MOSI/CLK stay on COM-1; COM-1's SS is fanned out
// by that camera's own motor-selection relay, so "which encoder is on the bus" is
// NOT separately controllable -- it IS the motor selection (HB1Select/HB2Select).
// Consequence: only the SELECTED camera's encoder can be read. Reading another
// one means throwing the H-bridge onto a different motor, so we never switch just
// to poll outside the inter-sweep pause (see pollNextEncoder). $ENC is tagged
// with the camera it came from, and the host keeps one unwrap accumulator each.
const uint32_t relaySettleMs = 20;   // relay contact bounce before SPI is trustworthy
int selectedCamera = 1;              // 1..3, mirrors HB1Select/HB2Select
uint32_t lastCameraSelectMs = 0;     // when the relays last moved
bool encoderDiscardNextRead = true;  // first read after a switch is thrown away

// Encoder USB report cadence, gated by mode: the closed-loop AF (M4/M5) needs a
// fresh shaft position often, but streaming that fast in the operational
// modes (M0/M1/...) just floods the host log and USB link for no benefit. So poll
// fast only in the focus modes and merely "every once in a while" elsewhere (a
// liveness heartbeat -- enough for the host to know the encoder is alive).
//
// The fast period bounds how fast the shaft may turn: the host unwraps the 12-bit
// angle by shortest path, so more than half a turn (2048 c) between two reports
// it RECEIVES folds a revolution. At 100 ms that was 20k c/s, and a continuous
// S3 train is ~39k c/s (850 c per 10 ms pulse + 12 ms gap) -- which, together
// with the equality rule above rejecting every in-motion read, is how the host
// lost whole turns on the 2026-11-02 / 11-12 legs. 25 ms allows 82k c/s, a 2x
// margin over S3. The host drops $ENC lines from its log, so the extra traffic
// (~15 bytes x 40 Hz) costs nothing there.
const uint32_t encoderReportFastMs = 25;    // M4/M5: closed-loop AF position feed
const uint32_t encoderReportSlowMs = 2000;  // other modes: liveness only
uint32_t lastEncoderReport = 0;


/*
float PI = 3.14159265;
float DEG_TO_RAD = PI / 180.0;
float RAD_TO_DEG = 180.0 / PI;
*/
int velocityLimit = 150000; // pulses per sec
int accelerationLimit = 150000000; // pulses per sec^2
int velocityLimitSlow = 1000; // pulses per sec
int accelerationLimitSlow = 2000000; // pulses per sec^2

int Positions = 13;  //Number of pictures in a sweep (set to m5Positions while in mode 5)
int basePositions = 13;  //Normal sweep positions (M0/M1/M2/M3)
int m5Positions = 40;  //Mode 5 (ground test) positions per sweep, user-adjustable via $P<n>*
int m5Index = 0;  //Current position index in the non-blocking mode-5 stepped sweep

int inputRes = 6400;  //pulses per rev, as defined in the MSP

// Nadir (vertical) mount ONLY: total side-to-side beam tilt. Was 60 (±30) with the 300 mm;
// three 400 mm need ±25 -> 50 (2026-12-13). Oblique motors are unchanged (see sweepAngleOblique).
// This is theta of the mount, not motor alpha.
float sweepAngleVertical = 50;
float m5SweepAngle = 10; //Mode-5 (ground test) total sweep angle (deg), user-adjustable via $W<n>*. Kept separate from sweepAngleVertical so leaving M5 restores the flight sweep. A narrow angle + many $P positions = small per-step angle so frames overlap and the host patch-tracker can follow.
float sweepAngleOblique = 50;  //Unchanged: total side-to-side for oblique camera motor (±25° mechanical)
float startAngle1 = -sweepAngleOblique*inputRes/2/360;

bool M0Exists = false;
bool M1Exists = false;
volatile bool SweepNeedsToStart = false;

// A motion failure is latched until an explicit setMode() successfully homes
// the configured axes. Navigation triggers cannot resume a faulted scan.
volatile bool motionArmed = false;  // also read by the navigation-trigger ISR
volatile bool motionFaultLatched = false;

bool SerialMessageComplete = false;
String SerialMessage;
String incomingSerialMessage;

bool Serial0MessageComplete = false;
String Serial0Message;
String incomingSerial0Message;

int mode = 0;  //Modes of operation. 0 = collection on, based on nav points from Topoflight; 1 = Collection ON, continous running; 2 = Slow and steady, for debugging and previwing
int sweepCount = 0;

int mechDelayFast = 20;  // post-HLFB settle before motionReadyForCapture; 5 ms was racing Continuous
int picDelayFast = 20;   // was 60: camera + GNSS EXT_EVENT are edge-triggered; 20 ms is enough pulse width
int mechDelaySlow = 400;
int picDelaySlow = 300;
int mechDelayCurr;
int picDelayCurr;
int sweepEndDelay = 500; // unused (legacy); left so old sketches/docs that name it still grep
int commandDelay = 10;   // only applied when a move actually starts (see MoveAbsolutePosition)
int minTimeBetweenFrames = 209; //The maximum FPS of the Kaya camera system is 4.8
int picsInPlaceDelay = 250;
// Cycle budget: 13 frames x 209 ms = 2717 ms is the camera floor. Everything after the last
// exposure (encoder poll, return-to-start) is fat on top of that. Target cycle ~2.71 s means
// that fat has to be near zero (HANDOFF 62).
bool triggerExternal = false;  //M4 lockstep: when true the mode stops self-triggering and
                               //the host fires every frame with "$T*". Set by $X1*/$X0*.
                               //Why: the bench display and the camera are two independent
                               //clocks. With M4 timing its own triggers the host cannot say
                               //WHEN a frame is taken, so the panel's redraw landed at an
                               //uncontrolled phase relative to the shutter and some frames
                               //recorded the LCD partway between two scene positions.
int i = 0;

int focusTimeIncrement = 10;
int str0 = 7000;   // extra-fine focus step: duty 7000 (~22%) AT a 3 ms pulse -- the
                   // shortest move that reliably turns the shaft on this rig (below
                   // this it only buzzes). $S0* selects this duty AND drops
                   // focusTimeIncrement to 3; $S1*-$S3* restore the 10 ms increment.
int str1 = 7000;
int str2 = 10000;
int str3 = 14000; 
int focusStrength = str3;  
int focusIncCount = 0;
int ackNumber = 0;

// Non-blocking DISCRETE focus-pulse train. A '+'/'-' command of length N is
// executed as N SEPARATE pulses -- H-bridge ON for focusTimeIncrement ms, then
// OFF for focusPulseGapMs ms -- NOT one continuous N*inc drive.
//
// Why discrete: a continuous burst let the motor ACCELERATE to several rev/s,
// which (a) made "encoder counts per pulse" nonlinear (a burst covered far more
// than N x the single-pulse step) and (b) spun the shaft PAST half a revolution
// between the 10 Hz $ENC samples, so the host's 12-bit absolute-encoder unwrap
// aliased and silently dropped whole revolutions (the count "barely moved" while
// the lens swept through focus). Pulsing discretely lets the shaft coast to rest
// in each gap, so every pulse is ~one calibrated increment and the encoder can
// never alias. serviceFocusPulse() sequences the train from loop() without
// blocking, so the camera trigger keeps firing on schedule.
//
// Bursts QUEUE (they do NOT replace each other): the host sends multi-leg moves
// as back-to-back commands (e.g. park_upward = a '-' dive immediately followed by
// a '+' seat). A "latest-command-wins" handler silently drops the first leg -- the
// dive never happened and the motor only did the seat (drove the WRONG way into
// the end stop). A small FIFO plays each burst to completion in order instead.
const int FOCUS_Q_LEN = 8;            // pending-burst ring buffer depth
int focusQDir[FOCUS_Q_LEN];           // +1 / -1 per queued burst
int focusQCount[FOCUS_Q_LEN];         // pulse count per queued burst
int focusQHead = 0;                   // index of the next burst to play
int focusQTail = 0;                   // index of the next free slot (head==tail => empty)
enum FocusPhase { FP_IDLE, FP_ON, FP_GAP };
FocusPhase focusPhase = FP_IDLE;      // where the current burst is in its ON/GAP cycle
int focusPulseDir = 0;                // +1 / -1 drive direction of the burst in progress
int focusPulsesRemaining = 0;         // pulses left AFTER the current one in this burst
uint32_t focusPhaseEndTime = 0;       // millis() deadline for the current ON or GAP phase
const uint32_t focusPulseGapMs = 12;  // OFF time between pulses -- lets the shaft settle so each pulse is ~one increment (tune up if the motor still coasts across pulses)

int serial0input;

uint32_t timeout = 8000; //Reduced from 18000 
uint32_t startTime;
uint32_t sweepStartTime;
long lastSweepTime;
uint32_t lastFrameTime;

// Vertical camera mechanism parameters
float theta_deg = 0; //Mirror mount angle, in degrees
float alpha_deg = 0; //Motor arm angle, in degrees
float theta = 0;  //Mirror mount angle, radians
float alpha = 0;  //Motor arm angle, radians
float l = 45.0;  //Motor arm length
float L = 80.0;  //Mirror mount arm length
float H = 157.4;  //Distance between motor shaft and mirror mount shaft
float C = 165.3;  //Conrod length.
float verticalAngles[64];  //Sized for the largest supported sweep (mode-5 ground test, up to 64 positions)

// Convergence parameters for numerical calculation
const float TOLERANCE = 0.0001;
const int MAX_ITER = 100;

bool Command = false;

// Point the H-bridge -- and therefore the SPI bus, since the same relays ground
// the encoders' SS lines -- at camera 1..3. Single place that touches
// HB1Select/HB2Select, so the selected camera, the settle deadline and the
// discard flag can never disagree with the relay state.
void selectCamera(int cam) {
  if (cam < 1 || cam > 3) {
    return;
  }
  // 0 at HB1Select selects camera 1 whatever HB2Select does; 1/0 selects
  // camera 2 and 1/1 selects camera 3.
  digitalWrite(HB1Select, cam != 1);
  digitalWrite(HB2Select, cam == 3);
  selectedCamera = cam;
  lastCameraSelectMs = millis();
  // The relays have just moved, so the next SPI read may catch contact bounce
  // AND it would be the first sample of a different shaft -- throw it away.
  encoderDiscardNextRead = true;
}

void setup() {
    M0Exists = false;
    M1Exists = false;
    SweepNeedsToStart = false;
    SerialMessageComplete = false;
    mode = 0;

    pinMode(TrigInterrupt, INPUT);
    pinMode(eventPin, OUTPUT);
    pinMode(camTrigPin, OUTPUT);
    pinMode(HB1Select, OUTPUT);
    pinMode(HB2Select, OUTPUT);
    focusMotorPin.Mode(Connector::OUTPUT_H_BRIDGE);  //H-bridge for focus motor
    digitalWrite(camTrigPin, true); //optocoupler outputs are reversed so it puts the camera trigger signal to low (0V)
    digitalWrite(eventPin, true);  //same for Gamad events
    selectCamera(1);
    
    focusMotorPin.State(0);
    attachInterrupt(digitalPinToInterrupt(TrigInterrupt), SweepOnTrig, FALLING);
    interrupts();


    // Sets the input clocking rate. This normal rate is ideal for ClearPath
    // step and direction applications.
    MotorMgr.MotorInputClocking(MotorManager::CLOCK_RATE_NORMAL);
    

    // Sets all motor connectors into step and direction mode.
    MotorMgr.MotorModeSet(MotorManager::MOTOR_ALL,
                          Connector::CPM_MODE_STEP_AND_DIR);

    // Set the motor's HLFB mode to bipolar PWM
    motor0.HlfbMode(MotorDriver::HLFB_MODE_HAS_BIPOLAR_PWM);
    motor1.HlfbMode(MotorDriver::HLFB_MODE_HAS_BIPOLAR_PWM);
    // Set the HFLB carrier frequency to 482 Hz
    motor0.HlfbCarrier(MotorDriver::HLFB_CARRIER_482_HZ);
    motor1.HlfbCarrier(MotorDriver::HLFB_CARRIER_482_HZ);

    // Sets the maximum velocity for each move
    motor0.VelMax(velocityLimit);
    motor1.VelMax(velocityLimit);

    // Set the maximum acceleration for each move
    motor0.AccelMax(accelerationLimit);
    motor1.AccelMax(accelerationLimit);

    // Sets up serial communication and waits up to 5 seconds for a port to open.
    // Serial communication is not required for this example to run.
    Serial.begin(baudRate);
    int SerialTimeout = 5000;
    startTime = millis();
    while (!Serial && millis() - startTime < SerialTimeout) {
        continue;
    }
    // Set up serial communication to send serial input over.
    startTime = millis();
    Serial0.begin(baudRate);
    Serial0.ttl(false);
    while (!Serial0 && millis() - startTime < SerialTimeout) {
        continue;
    }

    // AMT203S absolute encoder on COM-1 as an SPI master (mode 0 per the AMT20
    // datasheet: idle-low clock, sample on the leading edge).
    // ponytail: mode 0 is what the datasheet specifies; if the bench read comes
    // back as garbage/stuck, flip the phase to TRAIL_SAMPLE (mode 1) -- that pair
    // is the only clocking knob to try, and I can't verify it without the hardware.
    encoderPort.Mode(Connector::SPI);
    encoderPort.Speed(ENC_SPI_HZ);
    encoderPort.SpiClock(SerialDriver::SCK_LOW, SerialDriver::LEAD_SAMPLE);
    encoderPort.PortOpen();

    calculateMotorAngles ();

    // setMode performs the single startup discovery/homing sequence. Never
    // announce success after a failed home or re-enable a failed axis here.
    if (setMode(0)) {
      Serial0.println("$Homing completed successfully*");
    }

}

void loop() {
  switch (mode) {
    case 0:
      if (SweepNeedsToStart) { 
        Sweep();
        SweepNeedsToStart=false;
      }
      break;
    case 1:
      Sweep();
      break;  
    case 2:
      Sweep();
      break; 
    case 3:
      if (SweepNeedsToStart) { 
        Sweep();
      }
      break;
    case 4:
      if (!triggerExternal) { TakePicsInPlace(); }  //external: the host triggers via $T*
      break;
    case 5:
      SweepStepM5();
      break;
    case 6:
      TakePicsInPlace();
      break;
  }

    serviceFocusPulse();

    CheckMessages();

    reportEncoder();

}

void SweepOnTrig() {
  if (motionArmed && !motionFaultLatched) {
    SweepNeedsToStart = true;
  }
}

// Enqueue a discrete N-pulse burst in direction dir (+1/-1). serviceFocusPulse()
// plays it (and any already queued ahead of it) to completion, in order. Dropped
// if the queue is full -- the host paces itself via settle-and-verify, so that
// only happens under a runaway command stream.
void startFocusBurst(int dir, int count){
  if (count <= 0) return;
  int next = (focusQTail + 1) % FOCUS_Q_LEN;
  if (next == focusQHead) return;   // queue full: drop
  focusQDir[focusQTail] = dir;
  focusQCount[focusQTail] = count;
  focusQTail = next;
}

// Advance the non-blocking discrete focus-pulse FIFO: when idle, dequeue the next
// burst; within a burst, alternate ON (focusTimeIncrement ms) and GAP
// (focusPulseGapMs ms) for each pulse; a trailing GAP separates back-to-back
// bursts. Force-stops and flushes if the mode leaves M4/M5. Cheap enough to also
// call inside the trigger busy-waits so pulses sequence promptly instead of
// waiting for the next loop(). Wrap-safe deadline compare via signed subtraction.
void serviceFocusPulse(){
  if (mode != 4 && mode != 5){                  // left focus mode: stop and flush the queue
    focusMotorPin.State(0);
    focusPhase = FP_IDLE;
    focusPulsesRemaining = 0;
    focusQHead = focusQTail = 0;
    return;
  }
  if (focusPhase == FP_IDLE){
    if (focusQHead == focusQTail) return;       // nothing queued
    focusPulseDir = focusQDir[focusQHead];      // dequeue the next burst
    focusPulsesRemaining = focusQCount[focusQHead] - 1;   // this first pulse fires now
    focusQHead = (focusQHead + 1) % FOCUS_Q_LEN;
    focusMotorPin.State(focusPulseDir > 0 ? focusStrength : -focusStrength);
    focusPhase = FP_ON;
    focusPhaseEndTime = millis() + (uint32_t)focusTimeIncrement;
    return;
  }
  if ((int32_t)(millis() - focusPhaseEndTime) < 0) return;  // current phase still running
  if (focusPhase == FP_ON){
    focusMotorPin.State(0);                                 // pulse done -> OFF gap
    focusPhase = FP_GAP;
    focusPhaseEndTime = millis() + focusPulseGapMs;
  } else {                                                  // GAP done
    if (focusPulsesRemaining > 0){
      focusPulsesRemaining--;
      focusMotorPin.State(focusPulseDir > 0 ? focusStrength : -focusStrength);
      focusPhase = FP_ON;
      focusPhaseEndTime = millis() + (uint32_t)focusTimeIncrement;
    } else {
      focusPhase = FP_IDLE;   // burst complete (incl. trailing gap) -> next call pulls the next
    }
  }
}

void CheckMessages() {
  //Check if there's an incoming message, if so read it  
  checkSerialMessage();
  checkSerial0Message();   
    
  if (SerialMessageComplete) {
    hostOnSerial0 = false;   // the USB host is talking directly again: stop mirroring to RS232
    handleHostCommand();
    SerialMessageComplete=false;
  }

  if (Serial0MessageComplete) {
    // Peers may send "\r\n" after the '*'; the framer puts it at the head of the
    // NEXT message, which then no longer startsWith("$"). Trim it off.
    incomingSerial0Message.trim();
    if (incomingSerial0Message.equals("$Collectionon")){
      Host.print("Serial 0 message: "); Host.println(incomingSerial0Message);
      if (mode != 0){
        setMode(0);
      }
      Serial0.println("$Done*");
    }
    else if (incomingSerial0Message.startsWith("$Click")){
      if (motionArmed && !motionFaultLatched) { SweepNeedsToStart=true; }
    }
    else if (incomingSerial0Message.startsWith("$CollectionON")){
      Host.print("Serial 0 message: "); Host.println(incomingSerial0Message);
      setMode(1);
      Serial0.println("$Done*");
    }
    else if (incomingSerial0Message.startsWith("$CollectionOff")){
      Host.print("Serial 0 message: "); Host.println(incomingSerial0Message);
      if (mode != 0){
        setMode(0);
      }
      Serial0.println("$Done*");
    }
    else if (incomingSerial0Message.startsWith("$CollectionOFF")){
      Host.print("Serial 0 message: "); Host.println(incomingSerial0Message);
      stop();
      Serial0.println("$Done*");
    }
    else if (incomingSerial0Message.startsWith("$Sensor=")){
      reportMotionReadiness();
    }
    else if (incomingSerial0Message.startsWith("$AboutToEnter")){
      // Navigator's "line ahead" notice. The Simplex rig parks its mirror on it;
      // this board has nothing to pre-position, so it is acknowledged by silence.
    }
    else if (incomingSerial0Message.length() > 0){
      // Anything else on the RS232 port is a USB-style host command bridged by
      // Kmopoflight from the capture app. Run the very same handler; `Host`
      // mirrors its acks/debug onto Serial0 so the bridge can relay them back.
      hostOnSerial0 = true;
      incomingSerialMessage = incomingSerial0Message;
      if (incomingSerialMessage.startsWith("$")) {
        incomingSerialMessage += "*";   // the Serial0 framer consumed it; the host parser expects it
      }
      handleHostCommand();
    }
    Serial0MessageComplete=false;
  }
}

// USB host command set (also reached from Serial0 via the Kmopoflight bridge,
// see CheckMessages). Operates on incomingSerialMessage.
void handleHostCommand() {
    ackNumber++;
    Host.print("ack: ");
    Host.print(incomingSerialMessage);
    Host.print (";  A# ");
    Host.println (ackNumber);
   if (incomingSerialMessage.startsWith("$")){
      if (incomingSerialMessage.equals("$stop*")){
       stop();            
      }
      if (incomingSerialMessage.equals("$M0*")){  //Mode 0, which is nav point based (similar to CollectionOn). Waits for interrupt on DI-6 to start a sweep
        setMode(0);
      }
      if (incomingSerialMessage.equals("$M1*")){  //Mode 1, which is a fast constant sweep (Similar to CollectionON). Starts right away, with a delay of SweepEndDelay between sweeps
        setMode(1);
      }
      if (incomingSerialMessage.equals("$M2*")){  //Mode 2, which is a slow and steady sweep. This is used for tests and image quality assessment in flight
        setMode(2);
      }
      if (incomingSerialMessage.equals("$M3*")){  //Mode 3, which is a manual Continous/stop mode
        setMode(3);
      } 
      if (incomingSerialMessage.equals("$M4*")){  //Mode 4, which is a focus adjustmet mode, allowing control of H-bridge driven focus motors. Locks servos in mid position and fires
        setMode(4);
      }
      if (incomingSerialMessage.equals("$M5*")){  //Mode 5, ground test: continuous stepped sweep with host autofocus running in the background (focus +/- serviced between frames)
        setMode(5);
      }
      if (incomingSerialMessage.equals("$M6*")){  //Mode 6, timelapse: mirrors in mid position (like M4) firing once per second, host records full-res (like M0/M1)
        setMode(6);
      }
      if (incomingSerialMessage.startsWith("$P")){  //Set mode-5 (ground test) positions per sweep, e.g. "$P40*"
        int requested = incomingSerialMessage.substring(2).toInt();  //toInt stops at the trailing '*'
        if (requested < 2) { requested = 2; }
        if (requested > 64) { requested = 64; }  //clamp to verticalAngles[] size
        m5Positions = requested;
        Host.print(" M5 positions:");
        Host.println(m5Positions);
        if (mode==5) {  //apply live: recompute angles and restart the stepped sweep
          Positions = m5Positions;
          calculateMotorAngles();
          m5Index = 0;
        }
      }
      if (incomingSerialMessage.startsWith("$W")){  //Set the mode-5 ground-test sweep angle (deg), e.g. "$W6*". A narrow sweep + many $P positions = small per-step angle so consecutive frames overlap and the host patch-tracker can follow (a wide flight sweep jumps ~1.5 deg/frame and tracking fails). Leaving M5 restores sweepAngleVertical.
        float requested = incomingSerialMessage.substring(2).toFloat();  //toFloat stops at the trailing '*'
        if (requested < 1) { requested = 1; }
        if (requested > 60) { requested = 60; }
        m5SweepAngle = requested;
        Host.print(" M5 sweep angle (deg):");
        Host.println(m5SweepAngle);
        if (mode==5) {  //apply live: recompute angles and restart the stepped sweep
          calculateMotorAngles();
          m5Index = 0;
        }
      }
      if (incomingSerialMessage.equals("$T*")){  //Fires ONE camera trigger without disturbing the motors. Manual one-shot, and the host's per-frame trigger in M4 lockstep ($X1*).
        testClick();
      }
      if (incomingSerialMessage.equals("$E*")){  //Fires ONE GNSS event pulse, no camera, no motors.
        eventClick();
        Host.println("$EventFired*");
      }
      if (incomingSerialMessage.equals("$X1*")){  //M4 lockstep ON: stop self-triggering, wait for $T* per frame
        triggerExternal = true;
        if (!MoveAbsolutePosition(0, 0)) { return; }  //TakePicsInPlace re-centred the servos every frame; with it
                                     //suppressed, centre once here. Servos hold a commanded
                                     //position, so per-trigger re-centring would only add jitter
                                     //to the one thing that now has to be tightly timed.
        Host.println("Trigger: external, $T* per frame");
      }
      if (incomingSerialMessage.equals("$X0*")){  //M4 lockstep OFF: back to internally timed triggers
        triggerExternal = false;
        Host.println("Trigger: internal, timed");
      }
      if (incomingSerialMessage.startsWith("$FT")){  //Focus pulse time-increment in ms per '+'/'-' char, e.g. "$FT1*". Default 10 (normal AF). The backlash test drops it to 1 so it can scan sub-10ms open times to find the minimum move; it restores 10 afterwards. Clamped [1,100].
        int reqInc = incomingSerialMessage.substring(3).toInt();  //toInt stops at the trailing '*'
        if (reqInc < 1) { reqInc = 1; }
        if (reqInc > 100) { reqInc = 100; }
        focusTimeIncrement = reqInc;
        Host.print("Focus time increment ");
        Host.println(focusTimeIncrement);
      }
      if (incomingSerialMessage.startsWith("$SV")){  //Variable focus duty for the backlash/min-duty test, e.g. "$SV1200*". Lets the host drive GENTLER than str0 (below stiction) and ramp up to find the minimum duty that actually turns the shaft. Clamped to [0, str3].
        int requested = incomingSerialMessage.substring(3).toInt();  //toInt stops at the trailing '*'
        if (requested < 0) { requested = 0; }
        if (requested > str3) { requested = str3; }  //never exceed the coarsest fixed level
        focusStrength = requested;
        Host.print("Focus duty ");
        Host.println(focusStrength);
      }
      else if (incomingSerialMessage.equals("$S0*")){  //Extra-fine focus step: duty str0 (7000) at a 3 ms pulse -- the shortest reliable move.
        Host.println("Focus strength 0");
        focusStrength = str0;
        focusTimeIncrement = 3;  //fine step is a 3 ms pulse
      }
      if (incomingSerialMessage.equals("$S1*")){  //Mode 6, which is a slow "Take pics in place", for manual focus test
        Host.println("Focus strength 1");
        focusStrength = str1;
        focusTimeIncrement = 10;  //coarser steps use the normal 10 ms increment
      }  
      if (incomingSerialMessage.equals("$S2*")){  //Mode 6, which is a slow "Take pics in place", for manual focus test
        Host.println("Focus strength 2");
        focusStrength = str2;
        focusTimeIncrement = 10;
      }      
      if (incomingSerialMessage.equals("$S3*")){  //Mode 6, which is a slow "Take pics in place", for manual focus test
        Host.println("Focus strength 3");
        focusStrength = str3;
        focusTimeIncrement = 10;
      }
      // Selecting a camera moves BOTH the H-bridge and the encoder SPI bus --
      // the same relays do both. See selectCamera().
      if (incomingSerialMessage.equals("$C1*")){
        Host.println("Camera 1 set");
        selectCamera(1);
      } 
      if (incomingSerialMessage.equals("$C2*")){
        Host.println("Camera 2 set");
        selectCamera(2);
      } 
      if (incomingSerialMessage.equals("$C3*")){
        Host.println("Camera 3 set");
        selectCamera(3);
      }  

      if (incomingSerialMessage.equals("$reset*")){  //Resets. This includes cycling enable and rehoming. If motors had issues on startup this may solve it
        setup();
      }
      if (incomingSerialMessage.startsWith("$Click")){
       if (motionArmed && !motionFaultLatched) { SweepNeedsToStart=true; }
      }
                  
    }
    if (incomingSerialMessage.startsWith("+")){  //Sends pulse command to currently selected focus motor in positive direction
      Host.println(mode);
      if (mode==4 || mode==5) {
        // N chars => N discrete pulses (on/gap), sequenced by serviceFocusPulse().
        startFocusBurst(+1, incomingSerialMessage.length());
      }
    } 
    if (incomingSerialMessage.startsWith("-")){  //Sends pulse command to currently selected focus motor in negative direction
      if (mode==4 || mode==5) {
        startFocusBurst(-1, incomingSerialMessage.length());
      }
    }
    if (incomingSerialMessage.startsWith(">")){  //Lengthens time between pics in mode 4/5
      if (mode==4 || mode==5) {
        picsInPlaceDelay = picsInPlaceDelay +50;
        if (picsInPlaceDelay > 1500) {
          picsInPlaceDelay = 1500;
        }
        Host.print(" PicDelay:");
        Host.println(picsInPlaceDelay);
      }      
    }
    if (incomingSerialMessage.startsWith("<")){  //Shortens time between pics, down to the camera's max FPS (minTimeBetweenFrames)
      if (mode==4 || mode==5) {
        picsInPlaceDelay = picsInPlaceDelay -50;
        if (picsInPlaceDelay<minTimeBetweenFrames) {
          picsInPlaceDelay = minTimeBetweenFrames;
        }
        Host.print(" PicDelay:");
        Host.println(picsInPlaceDelay);
      }      
    }
    if (incomingSerialMessage.startsWith("?")){  //Send command in Mode 7
      if (mode==3) {
        if (motionArmed && !motionFaultLatched) { SweepNeedsToStart=true; }
        Host.println("Line start");
      }      
    }
    if (incomingSerialMessage.startsWith("!")){  //Send command in Mode 7
      if (mode==3) {
        SweepNeedsToStart=false;
        Host.println("Line end");
      }      
    }
}

void checkSerialMessage (){
  while (Serial.available()) {
    // get the new byte:
    char inChar = (char)Serial.read();
    // check if new line, and if not, add it to the message:    
    if (inChar == '\n') {
      SerialMessageComplete = true;
      incomingSerialMessage=SerialMessage;
      SerialMessage="";
      // Process exactly ONE complete message per call. Any further bytes
      // already buffered (e.g. the host sends "$M4*" immediately followed
      // by "$C2*" when entering focus mode) stay in the serial buffer and
      // are handled on the next loop. Draining the whole buffer here would
      // let a trailing command overwrite this one before CheckMessages()
      // ever acts on it -- which dropped the $M4* whenever it arrived mid
      // sweep, leaving the mirror running.
      return;
    }
    else {
    SerialMessage += inChar;
    }
  } 
}

void checkSerial0Message () {
  // Drain up to ONE complete '*'-terminated message per call, the way
  // checkSerialMessage() already does for USB. This used to consume a SINGLE
  // byte per call, so a message needed as many loop() iterations as it has
  // characters -- and in the sweeping modes loop() blocks inside Sweep() for a
  // whole sweep (~3 s), which stretched a 14-char "$Collectionon*" arriving on
  // the Kmopoflight bridge to ~45 s before the board ever acted on it.
  // Like the USB path, any bytes after the '*' stay buffered for the next call
  // so a trailing command cannot overwrite this one before CheckMessages()
  // acts on it.
  // ponytail: a command still waits up to one blocking Sweep() (~3 s) to be
  // READ at all, because loop() is where we get called from. Driving it to
  // ~0 means calling CheckMessages() from inside Sweep()'s settle/wait loops,
  // the way mode 5 (SweepStepM5) already returns to the main loop per step.
  while ((serial0input = Serial0.read()) != -1) {
    char inChar = (char)serial0input;
    if (inChar == '*') {
      Serial0MessageComplete = true;
      incomingSerial0Message=Serial0Message;
      Serial0Message="";
      return;
    }
    else {
      Serial0Message += inChar;
    }
  }
}

// One SPI byte to the AMT203S, releasing CS afterwards -- the AMT20 datasheet
// requires the CS line be released after EVERY byte, not just per transaction.
//
// WARNING (multi-encoder PCB): this only works because COM-1's SS line runs
// THROUGH the camera-selection relay contact. If SS is instead grounded straight
// from the relay, these SpiSsMode calls toggle a ClearCore pin connected to no
// encoder: the selected encoder sees CS held low for as long as its camera is
// selected, never gets the inter-byte release, and every read comes back -1.
//
// LINE_ON drives the line LOW (SerialBase::RtsSsPinState writes `mode ==
// LINE_OFF` to the pad, "ON is low voltage due to inversions"), which is the
// assert the active-low CSB wants. Do not "fix" the apparent polarity.
//
// Verified against the AMT20 series datasheet (CUI / Same Sky, "Serial Peripheral
// Interface Bus (SPI) on AMT203"), which states it twice over:
//   "Each byte transmitted must be followed by a release of the Chip Select
//    line (CSB)."
//   "CSB high resets the clock counter, and terminates any command sequence."
// So this is not a guard against a timing quirk -- CSB going high is the very
// thing that ENDS a command. Held low, the encoder never finishes interpreting
// rd_pos, so the echo the read loop waits for can never arrive. CUI's own sample
// sketch is byte-for-byte this function, 10 us delay included.
uint8_t encoderTransfer(uint8_t sendByte) {
  encoderPort.SpiSsMode(SerialDriver::LINE_ON);   // assert CS (CSB low)
  uint8_t data = encoderPort.SpiTransferData(sendByte);
  encoderPort.SpiSsMode(SerialDriver::LINE_OFF);  // release CS (CSB high)
  delayMicroseconds(10);                          // datasheet inter-byte guard
  return data;
}

// ONE read of the 12-bit absolute position (0..4095) from the AMT203S focus-shaft
// encoder. Returns ENC_READ_FAILED if the encoder never echoes rd_pos within the
// retry budget (e.g. not connected, wiring/level-shift fault) so a bad read is
// distinguishable from a real 0 position.
//
// Call readEncoderPosition() instead unless you specifically want an unverified
// single sample -- a lone read is not trustworthy right after a relay switch.
int readEncoderRaw() {
  uint8_t data = encoderTransfer(ENC_RD_POS);
  int tries = 0;
  while (data != ENC_RD_POS && tries++ < ENC_ECHO_TRIES) {
    data = encoderTransfer(ENC_NOP);  // encoder returns 0xA5 while it is busy
  }
  if (data != ENC_RD_POS) {
    return ENC_READ_FAILED;  // no acknowledgement -> read failed
  }
  int pos = (encoderTransfer(ENC_NOP) & 0x0F) << 8;  // MSB: only low 4 bits valid
  pos |= encoderTransfer(ENC_NOP);                    // LSB
  return pos;
}

// Position confirmed by two consecutive raw reads within ENC_AGREE_TOL counts of
// each other (the later one is returned), or ENC_READ_FAILED.
//
// Changing the chip-select over leaves the newly selected encoder's command
// state machine mid-sequence, and its first sample or two come back corrupted:
// either ENC_READ_FAILED, or -- worse -- a plausible count with the MSB byte
// dropped to 0x00 while the LSB is correct (3447 read as 119, 519 read as 7).
// The second kind is silently wrong, so the host would stamp it into frame
// metadata as a real lens position.
//
// Measured on the bench with all three encoders wired: ~0.1 bad samples per
// $Cn*, ALWAYS within 500 ms of the switch, and 0 errors in 576 reads while the
// selection was left static. So this is a per-switch hazard, not ambient noise.
// A fixed settle delay long enough to cover it (~500 ms) would add 1.5 s to
// a three-camera poll (~70 ms), against an inter-sweep pause of ~300 ms;
// requiring agreement costs one extra read (~0.3 ms) when the bus is healthy.
//
// During a focus move the two samples are ~0.2 ms apart (4-6 SPI bytes at 500 kHz
// plus the 10 us guards each), and the shaft moves 1-15 counts in that time
// depending on strength. So the pair is compared with a tolerance, modulo the
// 12-bit wrap (a shaft passing 4095 -> 0 mid-pair is not a disagreement). Exact
// equality, the rule until 2026-11-24, failed all four tries on every in-motion
// read, reported -1, and the host's unwrap then had to bridge several report
// periods of silence -- the mechanism behind the lost revolutions of sec.54.
int readEncoderPosition() {
  int prev = readEncoderRaw();
  for (int i = 1; i < ENC_AGREE_TRIES; i++) {
    int cur = readEncoderRaw();
    // ENC_READ_FAILED twice is agreement on "no encoder", not on a position --
    // keep trying, and fall through to the failure return if it never settles.
    if (cur != ENC_READ_FAILED && prev != ENC_READ_FAILED) {
      int d = abs(cur - prev);
      if (d > 2048) { d = 4096 - d; }   // shortest way round the single-turn wrap
      if (d <= ENC_AGREE_TOL) {
        return cur;
      }
    }
    prev = cur;
  }
  return ENC_READ_FAILED;
}

// Poll the focus-shaft encoder and stream its absolute position to the host over
// USB at a fixed cadence. Tagged "$ENC=<cam>,<pos>*" so the capture app can parse
// it without confusing it with the human-readable ack/debug lines, and so it knows
// WHICH camera's shaft the count belongs to; pos = -1 on a failed read. Cadence is mode-gated (see encoderReportFast/SlowMs): fast in the
// focus modes M4/M5 where AF consumes it, slow elsewhere so it doesn't spam the
// log. (The blocking sweep modes also only run loop() between sweeps.)
void reportEncoder() {
  uint32_t interval = (mode == 4 || mode == 5) ? encoderReportFastMs : encoderReportSlowMs;
  if (millis() - lastEncoderReport < interval) {
    return;
  }
  // Relays that have only just moved are still bouncing, and the bus is shared,
  // so a read now can come from neither shaft cleanly. Wait it out rather than
  // publish a reading we would have to retract.
  if (millis() - lastCameraSelectMs < relaySettleMs) {
    return;
  }
  lastEncoderReport = millis();
  if (encoderDiscardNextRead) {
    readEncoderRaw();  // throwaway: flush the state machine the switch interrupted
    encoderDiscardNextRead = false;
  }
  int pos = readEncoderPosition();
  // Tagged with the camera because the host keeps one unwrap accumulator per
  // encoder. An untagged count folded into the wrong accumulator would invent
  // up to half a revolution of travel that never happened.
  Host.print("$ENC=");
  Host.print(selectedCamera);
  Host.print(",");
  Host.print(pos);
  Host.println("*");
}

// Between-sweep encoder sample. Only the selected camera's encoder is on the
// bus (the same relays that pick the focus motor), so reading another lens
// means throwing the H-bridge onto a different motor. Mid-burst that would
// drive the wrong lens; a running or queued focus pulse therefore skips the
// poll. Drift is not a per-sweep event, so we do NOT pay for all three cameras
// every sweep: one camera per call, round-robin. At 13 frames/sweep that is
// ~39 frames between samples of any one lens (target was ~50). Cost is one
// relay settle (~20 ms) instead of three (~70-80 ms) -- the difference is the
// cycle-time fat that kept Total ~200 ms above Net (HANDOFF 62).
int encoderPollCam = 1;              // next camera (1..3) to sample between sweeps

void pollNextEncoder() {
  if (focusPhase != FP_IDLE || focusQHead != focusQTail) { return; }
  int restore = selectedCamera;
  int cam = encoderPollCam;
  selectCamera(cam);
  delay(relaySettleMs);
  readEncoderRaw();
  int pos = readEncoderPosition();
  Host.print("$ENC=");
  Host.print(cam);
  Host.print(",");
  Host.print(pos);
  Host.println("*");
  encoderPollCam = (cam % 3) + 1;
  // Restore before anything else can act on the selection: the focus +/-
  // buttons drive whatever is selected, so leaving it moved would silently
  // point the operator's next focus command at the wrong lens.
  selectCamera(restore);
  lastEncoderReport = millis();
}

bool EnableAndHome() {
  // On first startup discover available axes, retaining single-axis bench use.
  // Once an axis has homed, require it on every subsequent home: a failed
  // connected axis must not silently become an "absent" one.
  const bool discovering = !M0Exists && !M1Exists;
  const bool want0 = discovering || M0Exists;
  const bool want1 = discovering || M1Exists;
  motionArmed = false;
  SweepNeedsToStart = false;
  motor0.MoveStopAbrupt();
  motor1.MoveStopAbrupt();
  motor0.EnableRequest(false);
  motor1.EnableRequest(false);
  delay(30);
  // Fault clearing and enable cycling are confined to explicit recovery/home.
  if (want0) { motor0.ClearAlerts(); }
  if (want1) { motor1.ClearAlerts(); }
  if (want0) { motor0.EnableRequest(true); }
  if (want1) { motor1.EnableRequest(true); }
  const uint32_t homeStarted = millis();
  delay(commandDelay);
  Host.println("entering homing sequence");
  bool homed0 = false;
  bool homed1 = false;
  while (true) {
    const bool alert0 = want0 && motor0.StatusReg().bit.AlertsPresent;
    const bool alert1 = want1 && motor1.StatusReg().bit.AlertsPresent;
    homed0 = want0 && !alert0 && motor0.HlfbState() == MotorDriver::HLFB_ASSERTED;
    homed1 = want1 && !alert1 && motor1.HlfbState() == MotorDriver::HLFB_ASSERTED;
    if ((!want0 || homed0) && (!want1 || homed1)) { break; }
    if (!discovering && (alert0 || alert1)) {
      abortToSafeMode("alert during homing");
      return false;
    }
    if (uint32_t(millis() - homeStarted) >= timeout) { break; }
  }
  if (!homed0) { motor0.EnableRequest(false); }
  if (!homed1) { motor1.EnableRequest(false); }
  const bool success = discovering ? (homed0 || homed1)
                                  : ((!want0 || homed0) && (!want1 || homed1));
  if (!success) {
    abortToSafeMode("homing failed or timed out");
    return false;
  }
  if (discovering) {
    M0Exists = homed0;
    M1Exists = homed1;
  }
  // ClearCore's step reference does not follow the drive's internal homing.
  // Reset it only AFTER the relevant drive has successfully reached home.
  if (homed0) { motor0.PositionRefSet(0); Host.println("M0 homing success"); }
  if (homed1) { motor1.PositionRefSet(0); Host.println("M1 homing success"); }
  motionFaultLatched = false;
  SweepNeedsToStart = false;
  motionArmed = true;
  return true;
}

void Sweep(){
  if (!motionArmed || motionFaultLatched) { return; }
  sweepStartTime=millis();

  for (i=0; i<Positions; i++){
    int position0 = int(verticalAngles[i]*6400/360);
    int position1 = int(sweepAngleOblique*inputRes*i/(360*(Positions-1))+startAngle1);
    if (!MoveAbsolutePosition(position0, position1)) { return; }
    delay(mechDelayCurr);
    // Busy-wait the FPS floor (same as M5): a plain empty loop left focus pulses
    // stuck ON for the whole wait whenever a host command arrived mid-sweep.
    while ((millis()-lastFrameTime)<minTimeBetweenFrames){
      serviceFocusPulse();
    }
    if (!motionReadyForCapture()) { return; }
    digitalWrite(camTrigPin, false); //optocoupler outputs are reversed so it puts the camera trigger signal to high (3.3V)
    digitalWrite(eventPin, false);
    lastFrameTime = millis();
    // Pulse width busy-wait (not delay): same reason as TakePicsInPlace.
    while ((millis()-lastFrameTime) < (uint32_t)picDelayCurr){
      serviceFocusPulse();
    }
    digitalWrite(camTrigPin, true); //optocoupler outputs are reversed so it puts the camera trigger signal to low (0V)
    digitalWrite(eventPin, true);
    }
  calculateSweepTime();
  Serial0.println("$Done*");
  // One camera per sweep, round-robin (~39 frames between samples of each lens).
  pollNextEncoder();
  // Always return to position 0 with NO capture on the way back. Capture order must
  // stay 1..Positions then 1 again — a reverse sweep (shooting while returning) is
  // not acceptable. The next Sweep()'s first exposure is therefore position 1.
  if (!MoveAbsolutePosition(verticalAngles[0]*6400/360,startAngle1)) { return; }
  Serial0.println("$Ready*");
}

void SweepStepM5(){
  if (!motionArmed || motionFaultLatched) { return; }
  //Ground-test mode 5: a NON-BLOCKING stepped sweep. Each call moves the mirrors
  //to exactly one position, settles, and fires one frame, then RETURNS so the
  //main loop can run CheckMessages() and apply any host autofocus +/- pulses
  //before the next move. This is what lets the focus algorithm run "in the
  //background" while the mirrors traverse the FOV to simulate a moving scene.
  //Positions == m5Positions here; m5Index walks 0..Positions-1 and wraps
  //(continuous). In-position is verified by MoveAbsolutePosition (StepsComplete +
  //HLFB), then mechDelayCurr gives the mirror time to settle.
  if (m5Index == 0) {
    sweepStartTime = millis();
  }
  int position0 = int(verticalAngles[m5Index]*6400/360);
  int position1 = int(sweepAngleOblique*inputRes*m5Index/(360*(Positions-1))+startAngle1);
  if (!MoveAbsolutePosition(position0, position1)) { return; }
  delay(mechDelayCurr);
  while ((millis()-lastFrameTime)<minTimeBetweenFrames){
    serviceFocusPulse();  // stop a finished focus pulse without waiting for next loop()
    reportEncoder();      // keep the M5 $ENC cadence at encoderReportFastMs (see TakePicsInPlace)
  }
  if (!motionReadyForCapture()) { return; }
  digitalWrite(camTrigPin, false); //optocoupler outputs are reversed so it puts the camera trigger signal to high (3.3V)
  digitalWrite(eventPin, false);
  lastFrameTime = millis();
  while ((millis()-lastFrameTime) < (uint32_t)picDelayCurr){  // see TakePicsInPlace: not delay()
    serviceFocusPulse();
    reportEncoder();
  }
  digitalWrite(camTrigPin, true); //optocoupler outputs are reversed so it puts the camera trigger signal to low (0V)
  digitalWrite(eventPin, true);

  m5Index++;
  if (m5Index >= Positions) {
    m5Index = 0;  //continuous sweep
    calculateSweepTime();
    pollNextEncoder();  // one camera per wrap; same amortisation as Sweep()
  }
}

void TakePicsInPlace(){
  if (!motionReadyForCapture()) { return; }
    //Taking pictures continuosly in mid position.
    //picsInPlaceDelay is the trigger-to-trigger period (ms), gated the same way
    //as the sweep so M4 can run right up to the camera's max FPS
    //(minTimeBetweenFrames) for autofocus, instead of adding a fixed trailing
    //delay on top of the trigger pulse.
    while ((millis()-lastFrameTime)<picsInPlaceDelay){
      serviceFocusPulse();  // stop a finished focus pulse without waiting for next loop()
      reportEncoder();      // this wait IS the M4 loop: without it $ENC is pinned to the
                            // frame period (~209 ms, 4.8/s), not encoderReportFastMs
    }
    if (!motionReadyForCapture()) { return; }
    digitalWrite(camTrigPin, false); //optocoupler outputs are reversed so it puts the camera trigger signal to high (3.3V)
    lastFrameTime = millis();
    //Busy-wait, not delay(): a plain delay(60) here held a focus pulse that was ON energised
    //for the whole 60 ms (testClick had the same bug, fixed the same way), and silenced $ENC
    //for 60 ms per frame -- measured 94 ms max gap on the bench 2026-11-25, i.e. a 22k c/s
    //unwrap envelope against S3's ~39k c/s. The camera triggers on the edge; ~1 ms of
    //pulse-width jitter from the encoder read is irrelevant.
    while ((millis()-lastFrameTime) < (uint32_t)picDelayCurr){
      serviceFocusPulse();
      reportEncoder();
    }
    digitalWrite(camTrigPin, true); //optocoupler outputs are reversed so it puts the camera trigger signal to low (0V)
    if (!MoveAbsolutePosition(0, 0)) { return; }
}

void eventClick(){
    //Fires ONE pulse on eventPin only -- the GNSS EXT_EVENT input. No camera
    //trigger, no motor motion.
    //
    //Exists so the host can PROBE the GNSS link. The NMEA bridge sits on a
    //physical RS232 port (COM3), whose Windows description says nothing about
    //what is plugged into it, so "is the receiver there?" cannot be answered by
    //enumerating ports the way the USB Septentrio was. The host instead fires
    //this and waits for the bridge to emit the corresponding sentence: a reply
    //proves the whole chain (PCB output -> receiver EXT_EVENT -> bridge -> RS232
    //-> host), which is the only thing actually worth knowing.
    //
    //Deliberately NOT folded into $T*: in M4 lockstep the host fires $T* on every
    //frame, and pulsing EXT_EVENT there would inject an event per frame into the
    //receiver's log, which is exactly the stream the geotagging depends on being
    //one-event-per-trigger.
    digitalWrite(eventPin, false);  //optocoupler outputs are reversed: this asserts the event
    delay(picDelayCurr);            //same width as the per-frame event pulse in Sweep()
    digitalWrite(eventPin, true);
}

void testClick(){
    //Takes a single picture, without disturbing the motors.
    //
    //Busy-waits calling serviceFocusPulse() instead of delay()-ing, for the same reason
    //TakePicsInPlace does. A focus move is a TRAIN of short pulses (~focusTimeIncrement ms
    //on, focusPulseGapMs off) sequenced from loop(), and delay() does not service it: the
    //old delay(picsInPlaceDelay) here held the motor energised for up to 209 ms instead of
    //~10 ms, roughly a 20x overshoot. That never bit while $T* was a manual one-shot with
    //the lens parked, but in M4 lockstep the host fires $T* on every frame WHILE the
    //autofocus is driving the lens, which puts it straight on the hot path.
    //
    //The camera's max FPS is enforced BEFORE the pulse rather than as a trailing delay, so
    //a host whose cycle is already slower than minTimeBetweenFrames pays nothing for it,
    //and the host is never left waiting on the MCU after the frame it asked for.
    while ((millis()-lastFrameTime) < (uint32_t)minTimeBetweenFrames){
      serviceFocusPulse();
      reportEncoder();  // lockstep M4 ($X1*) spends its time here too
    }
    if (!motionReadyForCapture()) { return; }
    digitalWrite(camTrigPin, false); //optocoupler outputs are reversed so it puts the camera trigger signal to high (3.3V)
    lastFrameTime = millis();
    //Subtraction, not (millis() < end): that form breaks on the ~49-day millis() rollover.
    while ((millis()-lastFrameTime) < (uint32_t)picDelayCurr){
      serviceFocusPulse();
    }
    digitalWrite(camTrigPin, true); //optocoupler outputs are reversed so it puts the camera trigger signal to low (0V)
}

void stop() {
  // A normal operator stop still parks at centre. A faulted/disarmed rig must
  // not issue a recovery move or home implicitly.
  if (motionArmed && !motionFaultLatched) {
    if (!MoveAbsolutePosition(0, 0)) { return; }
  }
  motionArmed = false;
  SweepNeedsToStart = false;
  motor0.MoveStopAbrupt();
  motor1.MoveStopAbrupt();
  motor0.EnableRequest(false);
  motor1.EnableRequest(false);
  digitalWrite(camTrigPin, true);
  digitalWrite(eventPin, true);
  focusMotorPin.State(0);
  focusPhase = FP_IDLE;
  focusPulsesRemaining = 0;
  focusQHead = focusQTail = 0;
  mode = 0;
  i = 0;
  Host.println("Stopping");
}

void setupMotorsFast() {
 motor0.VelMax(velocityLimit);
 motor1.VelMax(velocityLimit);
 motor0.AccelMax(accelerationLimit);
 motor1.AccelMax(accelerationLimit);
 mechDelayCurr = mechDelayFast;
 picDelayCurr = picDelayFast;
}

void setupMotorsSlow() {
  motor0.VelMax(velocityLimitSlow);
  motor1.VelMax(velocityLimitSlow);
  motor0.AccelMax(accelerationLimitSlow);
  motor1.AccelMax(accelerationLimitSlow);
  mechDelayCurr = mechDelaySlow;
  picDelayCurr = picDelaySlow;
}

 bool setMode(int switchToMode) {
  SweepNeedsToStart=false;
  stop();
  if (!EnableAndHome()) { return false; }
  switch (switchToMode) {
    case 0: 
     mode = 0;
     Host.println("Mode 0: Collection On, Nav point based");          
     Positions = basePositions;
     calculateMotorAngles();
     setupMotorsFast();
    break;
    case 1:
     mode = 1;
     Host.println("Mode 1: Collection ON, continous");          
     Positions = basePositions;
     calculateMotorAngles();
     setupMotorsFast();
    break;
    case 2:
      mode = 2;
      Host.println("Mode 2: Slow and Steady");
      Positions = basePositions;
      calculateMotorAngles();
      setupMotorsSlow();
    break;
    case 3:
      mode = 3;
      Host.println("Mode 3: Collection ON Line by line");
      Positions = basePositions;
      calculateMotorAngles();
      setupMotorsFast();
    break;
    case 4:
     mode = 4;
     Host.println("Mode 4: Focus adjustment");
     setupMotorsFast();
     picsInPlaceDelay = minTimeBetweenFrames;  //AF runs at the camera's max FPS (209 ms floor); reset any leftover (e.g. M6's 1000 ms)
    break;
    case 5:
     mode = 5;
     Host.println("Mode 5: Ground test (stepped sweep + background autofocus)");
     Positions = m5Positions;
     calculateMotorAngles();
     setupMotorsFast();
     m5Index = 0;
     picsInPlaceDelay = minTimeBetweenFrames;  //AF runs at the camera's max FPS (209 ms floor); reset any leftover
    break;
    case 6:
     mode = 6;
     Host.println("Mode 6: Timelapse (mid position, 1 Hz, full-res recording)");
     setupMotorsFast();
     picsInPlaceDelay = 1000;  //one trigger per second
    break;
  }
  // M4/M6 may trigger immediately on the next loop; centre before that first
  // exposure, not only after it. The normal per-frame delays remain unchanged.
  if ((switchToMode == 4 || switchToMode == 6) && !MoveAbsolutePosition(0, 0)) {
    return false;
  }
  if (!motionReadyForCapture()) { return false; }
  Serial0.println("$Ready*");
  return true;
 }

 void calculateMotorAngles () {
  Host.println("calculating angles");
  float span = (mode==5) ? m5SweepAngle : sweepAngleVertical;  //M5 ground test uses its own narrow, tunable sweep; flight keeps sweepAngleVertical (±25 -> 50)
  for (i=0; i<Positions; i++){
    theta_deg = (span/2)-i*span/(Positions-1);
    theta = theta_deg * DEG_TO_RAD;
    // Initial guess (radians)
    alpha = 2*theta;
    int iter = 0;
    while (iter < MAX_ITER) {
      float f = l*l + L*L + H*H 
              - 2*l*L*cos(alpha - theta) 
              + 2*l*H*sin(alpha) 
              - 2*H*L*sin(theta) 
              - C*C;

      float df = 2*l*L*sin(alpha - theta) + 2*l*H*cos(alpha); // derivative w.r.t alpha

      float delta = f / df;
      alpha -= delta;
      iter++;

      if (fabs(delta) < TOLERANCE) {
        break;
      }
    }
    alpha_deg = alpha * RAD_TO_DEG; 
    Host.print (theta_deg);
    Host.print ("  -->  ");
    Host.println(alpha_deg);
    verticalAngles[i] = alpha_deg;
  }
 }


bool MoveAbsolutePosition(int position0, int position1) {
  if (motionFaultLatched) { return false; }
  if (!motionArmed || (!M0Exists && !M1Exists)) {
    abortToSafeMode("move requested without homed, enabled axes");
    return false;
  }
  if ((M0Exists && motor0.StatusReg().bit.AlertsPresent) ||
      (M1Exists && motor1.StatusReg().bit.AlertsPresent)) {
    abortToSafeMode("alert before move");
    return false;
  }
  // Already at the commanded pose (Continuous wrap: return left us on station 0):
  // do NOT call Move(). A zero-distance Move() can briefly clear StepsComplete/HLFB;
  // the old post-Move "already there" fast path then returned true and raced
  // motionReadyForCapture into SAFE ABORT — Focus (M4) never moves, so it lived.
  const bool already0 = !M0Exists || (motor0.StepsComplete() &&
                        motor0.PositionRefCommanded() == position0 &&
                        motor0.HlfbState() == MotorDriver::HLFB_ASSERTED);
  const bool already1 = !M1Exists || (motor1.StepsComplete() &&
                        motor1.PositionRefCommanded() == position1 &&
                        motor1.HlfbState() == MotorDriver::HLFB_ASSERTED);
  if (already0 && already1) { return true; }

  const uint32_t moveStarted = millis();
  // ClearCore also returns false for an already-complete, zero-distance move.
  // Accept that case, but never treat a rejected nonzero move as successful.
  if (M0Exists && !motor0.Move(position0, MotorDriver::MOVE_TARGET_ABSOLUTE) &&
      !(motor0.StepsComplete() && motor0.PositionRefCommanded() == position0)) {
    abortToSafeMode("M0 rejected move");
    return false;
  }
  if (M1Exists && !motor1.Move(position1, MotorDriver::MOVE_TARGET_ABSOLUTE) &&
      !(motor1.StepsComplete() && motor1.PositionRefCommanded() == position1)) {
    abortToSafeMode("M1 rejected move");
    return false;
  }
  delay(commandDelay);
  while (true) {
    if ((M0Exists && motor0.StatusReg().bit.AlertsPresent) ||
        (M1Exists && motor1.StatusReg().bit.AlertsPresent)) {
      abortToSafeMode("alert during move");
      return false;
    }
    if (uint32_t(millis() - moveStarted) >= timeout) {
      abortToSafeMode("move timed out");
      return false;
    }
    const bool done0 = !M0Exists || (motor0.StepsComplete() &&
                          motor0.HlfbState() == MotorDriver::HLFB_ASSERTED);
    const bool done1 = !M1Exists || (motor1.StepsComplete() &&
                          motor1.HlfbState() == MotorDriver::HLFB_ASSERTED);
    if (done0 && done1) { return true; }
    // In M4/M5 do not leave a focus pulse energized throughout a slow mirror
    // wait. Do not dispatch host commands recursively from this wait.
    serviceFocusPulse();
    reportEncoder();
  }
}

void abortToSafeMode(const char *reason) {
  // Stop hardware first; diagnostics must not delay the stop. Never cycle
  // enable here: this rig homes on enable, so that would restart motion.
  motionFaultLatched = true;
  motionArmed = false;
  SweepNeedsToStart = false;
  digitalWrite(camTrigPin, true);
  digitalWrite(eventPin, true);
  motor0.MoveStopAbrupt();
  motor1.MoveStopAbrupt();
  motor0.EnableRequest(false);
  motor1.EnableRequest(false);
  focusMotorPin.State(0);
  focusPhase = FP_IDLE;
  focusPulsesRemaining = 0;
  focusQHead = focusQTail = 0;
  mode = 0;
  i = 0;
  m5Index = 0;
  // USB host always gets the machine-readable fault; RS232 gets exactly one
  // copy, whether or not Host is currently mirroring to that port.
  Host.println("$Fault*");
  if (!hostOnSerial0) { Serial0.println("$Fault*"); }
  Host.print("SAFE ABORT: ");
  Host.println(reason);
  Host.println("Motion disabled; select a mode to re-home before resuming.");
}

static bool axesReadyNow() {
  if (!motionArmed || motionFaultLatched || (!M0Exists && !M1Exists)) { return false; }
  if (M0Exists && (motor0.StatusReg().bit.AlertsPresent || !motor0.StepsComplete() ||
                   motor0.HlfbState() != MotorDriver::HLFB_ASSERTED)) { return false; }
  if (M1Exists && (motor1.StatusReg().bit.AlertsPresent || !motor1.StepsComplete() ||
                   motor1.HlfbState() != MotorDriver::HLFB_ASSERTED)) { return false; }
  return true;
}

bool motionReadyForCapture() {
  if (motionFaultLatched) { return false; }
  // HLFB can dip for a few ms after a just-finished MoveAbsolutePosition; aborting
  // on the first sample killed Continuous after an otherwise-good sweep (Net≈2717)
  // while Focus (idle at centre) kept triggering. Retry briefly before SAFE ABORT.
  const uint32_t t0 = millis();
  while (true) {
    if (axesReadyNow()) { return true; }
    if (uint32_t(millis() - t0) >= 50) { break; }
    serviceFocusPulse();
  }
  abortToSafeMode("axis not ready before camera trigger");
  return false;
}

void reportMotionReadiness() {
  // Status query only — must NOT abort (motionReadyForCapture does).
  if (!motionArmed || motionFaultLatched || !axesReadyNow()) {
    Serial0.println("$Fault*");
  } else {
    Serial0.println("$Ready*");
  }
}

void calculateSweepTime() {
  sweepCount++;
  int totalSweepTime = millis()-lastSweepTime;
  int netSweepTime = millis()-sweepStartTime;
  lastSweepTime = millis();
  Host.print ("Swp# ");
  Host.print (sweepCount);
  Host.print (";  Total sweep time ");
  Host.print(totalSweepTime);
  Host.print (";  Net sweep time "); 
  Host.println(netSweepTime);
}

 ///**********************SUPPORT FUNCTIONS FROM CLEARCORE*************************//////



 void PrintAlerts(){
	// report status of alerts
 	Host.println("Alerts present: ");
	if(motor0.AlertReg().bit.MotionCanceledInAlert){
		Host.println("Motor0:    MotionCanceledInAlert "); }
	if(motor0.AlertReg().bit.MotionCanceledPositiveLimit){
		Host.println("Motor0:    MotionCanceledPositiveLimit "); }
	if(motor0.AlertReg().bit.MotionCanceledNegativeLimit){
		Host.println("Motor0:    MotionCanceledNegativeLimit "); }
	if(motor0.AlertReg().bit.MotionCanceledSensorEStop){
		Host.println("Motor0:    MotionCanceledSensorEStop "); }
	if(motor0.AlertReg().bit.MotionCanceledMotorDisabled){
		Host.println("Motor0:    MotionCanceledMotorDisabled "); }
	if(motor0.AlertReg().bit.MotorFaulted){
		Host.println("Motor0:    MotorFaulted ");
	}
  if(motor1.AlertReg().bit.MotionCanceledInAlert){
		Host.println("Motor1:    MotionCanceledInAlert "); }
	if(motor1.AlertReg().bit.MotionCanceledPositiveLimit){
		Host.println("Motor1:    MotionCanceledPositiveLimit "); }
	if(motor1.AlertReg().bit.MotionCanceledNegativeLimit){
		Host.println("Motor1:    MotionCanceledNegativeLimit "); }
	if(motor1.AlertReg().bit.MotionCanceledSensorEStop){
		Host.println("Motor1:    MotionCanceledSensorEStop "); }
	if(motor1.AlertReg().bit.MotionCanceledMotorDisabled){
		Host.println("Motor1:    MotionCanceledMotorDisabled "); }
	if(motor1.AlertReg().bit.MotorFaulted){
		Host.println("Motor1:    MotorFaulted ");
	}
 }

