(* SPDX-License-Identifier: MIT

   The benchmark program of apps/plcbench: a filling and capping station with a conveyor, the way
   such a machine is programmed in practice, and one small program per group of instructions.
   compile.mjs compiles it to program.img; each program is a task of its own.

     MACHINE      the typical automation program: mode and start/stop logic, four supervised motors,
                  the filling sequence (CASE with timers), analog scaling with filter and limits, a
                  temperature PI controller, counters, the alarm list, production figures
     B_BITS ...   one group of instructions each, straight-line code without loops
     SIM          the plant: answers MACHINE's outputs with inputs. Runs before each MACHINE cycle and
                  is not measured *)

TYPE
  E_Step : (Idle, FeedIn, Fill, Settle, Cap, FeedOut, Fault);
  S_Analog : STRUCT
    raw : INT; lo : REAL; hi : REAL := 100.0; limLow : REAL := 5.0; limHigh : REAL := 95.0;
    value : REAL; low : BOOL; high : BOOL;
  END_STRUCT;
END_TYPE

VAR_GLOBAL
  (* inputs *)
  I_Start : BOOL; I_Stop : BOOL; I_EStopOk : BOOL := TRUE; I_GuardClosed : BOOL := TRUE;
  I_Auto : BOOL := TRUE; I_Ack : BOOL; I_BottleIn : BOOL; I_BottleFill : BOOL; I_BottleOut : BOOL;
  I_CapDown : BOOL; I_AirOk : BOOL := TRUE;
  I_Run : ARRAY[0..3] OF BOOL;
  I_Ai : ARRAY[0..3] OF INT;
  (* outputs *)
  Q_Motor : ARRAY[0..3] OF BOOL;
  Q_Valve : BOOL; Q_Capper : BOOL; Q_Heater : BOOL; Q_LampGreen : BOOL; Q_LampRed : BOOL; Q_Horn : BOOL;
  Q_AlarmWord : WORD;
  Q_HeaterPower : INT;
  (* checked by the benchmark *)
  G_Bottles : DINT;
  G_Faults : DINT;
END_VAR

FUNCTION SCALE : REAL
VAR_INPUT raw : INT; lo : REAL; hi : REAL; END_VAR
SCALE := lo + INT_TO_REAL(raw) * (hi - lo) / 27648.0;
END_FUNCTION

(* A motor with run feedback: start delay, feedback supervision, operating time. *)
FUNCTION_BLOCK FB_MOTOR
VAR_INPUT cmd : BOOL; enable : BOOL; feedback : BOOL; ack : BOOL; END_VAR
VAR_OUTPUT out : BOOL; running : BOOL; fault : BOOL; starts : DINT; END_VAR
VAR startDelay : TON; watch : TON; edge : R_TRIG; END_VAR
startDelay(IN := cmd AND enable AND NOT fault, PT := T#50ms);
out := startDelay.Q;
watch(IN := out AND NOT feedback, PT := T#500ms);
IF watch.Q THEN fault := TRUE; END_IF;
IF ack AND NOT out THEN fault := FALSE; END_IF;
running := out AND feedback;
edge(CLK := running);
IF edge.Q THEN starts := starts + 1; END_IF;
END_FUNCTION_BLOCK

(* PI controller with output limits and anti-windup. *)
FUNCTION_BLOCK FB_PI
VAR_INPUT enable : BOOL; sp : REAL; pv : REAL; kp : REAL := 2.0; ki : REAL := 0.05; END_VAR
VAR_OUTPUT y : REAL; END_VAR
VAR e : REAL; i : REAL; END_VAR
IF enable THEN
  e := sp - pv;
  y := kp * e + i;
  IF y > 100.0 THEN
    y := 100.0;
  ELSIF y < 0.0 THEN
    y := 0.0;
  ELSE
    i := i + ki * e;
  END_IF;
ELSE
  i := 0.0; y := 0.0;
END_IF;
END_FUNCTION_BLOCK

PROGRAM MACHINE
VAR
  run : BOOL; safe : BOOL; permit : BOOL; anyFault : BOOL; blink : BOOL;
  motor : ARRAY[0..3] OF FB_MOTOR;
  cmd : ARRAY[0..3] OF BOOL;
  ai : ARRAY[0..3] OF S_Analog;
  state : E_Step; tFill : TON; tSettle : TON; tCap : TON; tStep : TON; tBlink : TON;
  startEdge : R_TRIG; ackEdge : R_TRIG; outEdge : R_TRIG;
  boxCounter : CTU; boxes : DINT;
  temperature : FB_PI;
  alarm : ARRAY[0..15] OF BOOL; alarmOld : ARRAY[0..15] OF BOOL;
  firstAlarm : INT := -1; alarmCount : INT; newAlarm : BOOL;
  i : INT; w : WORD; cycles : DINT; perMille : DINT; rejected : DINT;
END_VAR
(* safety, operating mode, start/stop *)
safe := I_EStopOk AND I_GuardClosed AND I_AirOk;
startEdge(CLK := I_Start);
ackEdge(CLK := I_Ack);
run := (run OR (startEdge.Q AND I_Auto)) AND I_Stop = FALSE AND safe AND NOT anyFault;
permit := safe AND (run OR NOT I_Auto);

(* analog inputs: scaling, first-order filter, limits with hysteresis *)
FOR i := 0 TO 3 DO
  ai[i].raw := I_Ai[i];
  ai[i].value := ai[i].value + 0.2 * (SCALE(ai[i].raw, ai[i].lo, ai[i].hi) - ai[i].value);
  ai[i].high := ai[i].value > ai[i].limHigh OR (ai[i].high AND ai[i].value > ai[i].limHigh - 2.0);
  ai[i].low := ai[i].value < ai[i].limLow OR (ai[i].low AND ai[i].value < ai[i].limLow + 2.0);
END_FOR;

(* the filling sequence *)
tStep(IN := state <> Idle AND state <> Fault, PT := T#20s);
tFill(IN := state = Fill, PT := T#800ms);
tSettle(IN := state = Settle, PT := T#200ms);
tCap(IN := state = Cap AND I_CapDown, PT := T#150ms);
CASE state OF
  Idle:    IF run AND I_BottleIn THEN state := FeedIn; END_IF;
  FeedIn:  IF I_BottleFill THEN state := Fill; END_IF;
  Fill:    IF tFill.Q THEN state := Settle; END_IF;
  Settle:  IF tSettle.Q THEN state := Cap; END_IF;
  Cap:     IF tCap.Q THEN state := FeedOut; END_IF;
  FeedOut: IF I_BottleOut THEN state := Idle; END_IF;
  Fault:   IF ackEdge.Q AND safe THEN state := Idle; END_IF;
END_CASE;
IF tStep.Q OR (anyFault AND state <> Idle) THEN state := Fault; END_IF;
Q_Valve := state = Fill AND permit;
Q_Capper := state = Cap AND permit;

(* drives *)
cmd[0] := state = FeedIn OR state = FeedOut;
cmd[1] := run;
cmd[2] := Q_Valve OR state = Settle;
cmd[3] := run AND ai[1].value > 20.0;
anyFault := FALSE;
FOR i := 0 TO 3 DO
  motor[i](cmd := cmd[i], enable := permit, feedback := I_Run[i], ack := ackEdge.Q);
  Q_Motor[i] := motor[i].out;
  anyFault := anyFault OR motor[i].fault;
END_FOR;

(* heating: PI controller, pulse-width output *)
temperature(enable := run, sp := 65.0, pv := ai[0].value);
Q_HeaterPower := REAL_TO_INT(temperature.y * 10.0);
Q_Heater := DINT_TO_INT(cycles MOD 100) * 10 < Q_HeaterPower;

(* counting *)
outEdge(CLK := I_BottleOut);
IF outEdge.Q THEN
  G_Bottles := G_Bottles + 1;
  IF ai[2].low OR ai[2].high THEN rejected := rejected + 1; END_IF;
END_IF;
boxCounter(CU := I_BottleOut, R := boxCounter.Q, PV := 12);
IF boxCounter.Q THEN boxes := boxes + 1; END_IF;
IF G_Bottles > 0 THEN perMille := 1000 - rejected * 1000 / G_Bottles; END_IF;

(* alarms: list, first alarm, alarm word *)
alarm[0] := NOT I_EStopOk;
alarm[1] := NOT I_GuardClosed;
alarm[2] := NOT I_AirOk;
alarm[3] := state = Fault;
FOR i := 0 TO 3 DO
  alarm[4 + i] := motor[i].fault;
  alarm[8 + i] := ai[i].high;
  alarm[12 + i] := ai[i].low;
END_FOR;
w := 0; alarmCount := 0; newAlarm := FALSE;
FOR i := 0 TO 15 DO
  IF alarm[i] THEN
    w := w OR SHL(WORD#1, i);
    alarmCount := alarmCount + 1;
    IF NOT alarmOld[i] THEN
      newAlarm := TRUE;
      IF firstAlarm < 0 THEN firstAlarm := i; END_IF;
    END_IF;
  END_IF;
  alarmOld[i] := alarm[i];
END_FOR;
IF alarmCount = 0 THEN firstAlarm := -1; END_IF;
IF newAlarm THEN G_Faults := G_Faults + 1; END_IF;
Q_AlarmWord := w;

(* signal lamps *)
tBlink(IN := NOT tBlink.Q, PT := T#500ms);
IF tBlink.Q THEN blink := NOT blink; END_IF;
Q_LampGreen := run OR (safe AND blink);
Q_LampRed := w <> 0 AND blink;
Q_Horn := newAlarm OR (Q_Horn AND NOT ackEdge.Q AND w <> 0);
cycles := cycles + 1;
END_PROGRAM

(* ---- one group of instructions each ----------------------------------------------------- *)
PROGRAM B_BITS
VAR a : BOOL := TRUE; b : BOOL; c : BOOL := TRUE; d : BOOL; e : BOOL; f : BOOL; g : BOOL; h : BOOL;
    w1 : WORD := 16#A5C3; w2 : WORD; w3 : WORD; END_VAR
d := a AND b OR c AND NOT d;
e := (a OR d) AND (b OR c) AND NOT f;
f := a XOR e XOR d;
g := (g OR e) AND NOT f;
h := a AND b AND c OR d AND e AND f OR NOT g;
b := h AND NOT b;
a := (a AND NOT e) OR (f AND g) OR b;
c := NOT (a AND b) AND (d OR h);
w2 := (w1 AND 16#0FF0) OR (w3 AND 16#F00F);
w3 := SHL(w2, 3) XOR SHR(w1, 2);
w1 := ROL(w1, 1);
d := (w3 AND 16#0010) <> 0;
END_PROGRAM

PROGRAM B_INTEGER
VAR a : DINT := 12345; b : DINT := 77; c : DINT; d : DINT; i : INT := 3; j : INT; k : INT; hit : DINT; END_VAR
c := a * 3 + b;
d := c / 7 - a MOD 100;
a := a + d MOD 1000 - 250;
b := (b * 5 + 13) MOD 4096;
i := i + 7;
j := i * 2 - k;
k := (j + i) / 3;
IF c > d AND a >= b THEN hit := hit + 1; END_IF;
IF i < j OR k = 5 THEN hit := hit + 2; END_IF;
IF a < -100000 OR a > 100000 THEN a := 0; END_IF;
END_PROGRAM

PROGRAM B_REAL
VAR x : REAL := 1.5; y : REAL := 20.0; z : REAL; f : REAL; s : REAL; n : INT := 1234; hit : BOOL; END_VAR
z := x * y + 3.25;
f := f + 0.1 * (z - f);
s := (f - 4.0) / 16.0 * 100.0;
x := x + 0.01 * (s - x * 10.0);
y := y - 0.125 * (y - 12.0) + 0.5;
z := INT_TO_REAL(n) * 10.0 / 27648.0;
hit := s > 80.0 OR s < -20.0 OR z >= y;
IF x > 1000.0 THEN x := 1.0; END_IF;
s := SQRT(ABS(s)) + z;
END_PROGRAM

PROGRAM B_TIMERS
VAR t1 : TON; t2 : TOF; t3 : TP; c1 : CTU; e1 : R_TRIG; e2 : F_TRIG; l : RS; x : BOOL; n : DINT; END_VAR
t1(IN := NOT t1.Q, PT := T#70ms);
x := x XOR t1.Q;
t2(IN := x, PT := T#40ms);
t3(IN := x, PT := T#30ms);
e1(CLK := t2.Q);
e2(CLK := t3.Q);
c1(CU := e1.Q, R := c1.Q, PV := 10);
l(S := e1.Q, R1 := e2.Q);
IF l.Q1 THEN n := n + 1; END_IF;
END_PROGRAM

FUNCTION F_ADD3 : DINT
VAR_INPUT a : DINT; b : DINT; c : DINT; END_VAR
F_ADD3 := a + b + c;
END_FUNCTION

FUNCTION_BLOCK FB_ACC
VAR_INPUT x : DINT; END_VAR
VAR_OUTPUT y : DINT; END_VAR
y := y + x;
END_FUNCTION_BLOCK

PROGRAM B_CALLS
VAR p : FB_ACC; q : FB_ACC; r : DINT; END_VAR
r := F_ADD3(r, 1, 2);
p(x := r);
r := F_ADD3(p.y, r, 3);
q(x := r);
r := F_ADD3(q.y, p.y, -5);
p(x := 1);
q(x := 2);
r := F_ADD3(1, 2, 3);
END_PROGRAM

PROGRAM B_CONTROL
VAR st : INT; n : INT; i : INT; sum : DINT; v : ARRAY[0..15] OF INT; END_VAR
CASE st OF
  0: st := 1;
  1, 2: st := st + 1;
  3: st := 5;
  5..7: st := st + 1;
ELSE
  st := 0;
END_CASE;
sum := 0;
FOR i := 0 TO 15 DO
  v[i] := v[i] + i;
  IF v[i] > 1000 THEN v[i] := 0; END_IF;
  sum := sum + v[i];
END_FOR;
n := 5;
WHILE n > 0 DO n := n - 1; END_WHILE;
END_PROGRAM

(* ---- the plant (not measured) ----------------------------------------------------------- *)
PROGRAM SIM
VAR t : DINT; pos : INT; level : INT := 12000; temp : INT := 6000; i : INT; caps : INT; END_VAR
t := t + 1;
I_Start := t MOD 500 < 5;
I_Stop := FALSE;
I_EStopOk := t MOD 6000 > 20;                              (* an emergency stop every minute *)
I_Ack := t MOD 500 > 480;
IF t MOD 9000 < 80 THEN I_Run[3] := FALSE; ELSE I_Run[3] := Q_Motor[3]; END_IF; (* a motor fault *)
FOR i := 0 TO 2 DO I_Run[i] := Q_Motor[i]; END_FOR;
IF Q_Motor[0] THEN pos := pos + 1; END_IF;
IF pos >= 100 THEN pos := 0; END_IF;
I_BottleIn := pos < 10 OR pos >= 90;   (* the next bottle waits behind the one leaving *)
I_BottleFill := pos >= 40 AND pos < 50;
I_BottleOut := pos >= 90;
IF Q_Capper THEN caps := MIN(caps + 1, 10); ELSE caps := 0; END_IF;
I_CapDown := caps >= 10;
IF Q_Heater THEN temp := MIN(temp + 20, 27000); ELSE temp := MAX(temp - 10, 0); END_IF;
IF Q_Valve THEN level := level - 8; ELSIF level < 14000 THEN level := level + 3; END_IF;
I_Ai[0] := temp;
I_Ai[1] := level;
I_Ai[2] := DINT_TO_INT(t * 5 MOD 27648);
I_Ai[3] := 13824;
END_PROGRAM
