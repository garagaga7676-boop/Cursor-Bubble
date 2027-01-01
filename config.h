// All settings of cursor-bubble. Change a value, then run: make restart
// Sizes are in screen pixels (before display scaling), times in seconds, speeds in pixels per second.

// ------------------------------------------------------------ Look
#define HEAD_COLOR  0xdcbc8c  // color of the ring on the cursor, as 0xRRGGBB
#define TAIL_COLOR  0xdcbc8c  // color of the ring that follows; if it differs, the two blend where they melt together
#define OPACITY         0.6   // how see-through the rings are: 1 = solid, 0.5 = half transparent, 0 = invisible
#define HEAD_SIZE      17.0   // radius of the head
#define TAIL_SIZE      14.0   // radius of the tail
#define LINE            2.4   // thickness of the outline
#define MELT           26.0   // how eagerly the rings flow together; higher = from further away, and a bigger ring at rest
#define TAIL_STRETCH    0.26  // how long the tail gets when it flies fast; 0 = always round

// ------------------------------------------------------------ Head
#define BOUNCE          0.25  // 0 = solid, 1 = trampoline: how far the head bulges and wobbles when the tail hits it
#define FOLLOW         26.0   // how tightly the head sticks to the cursor; lower = lazier

// ------------------------------------------------------------ Tail in flight
#define GRAVITY      4200.0   // pull of the head on the tail; higher = the tail arrives sooner and hits harder
#define GRAVITY_NEAR    0.6   // extra pull close to the head; 0 = the same pull at any distance
#define AIR             0.15  // loss of linear speed; 0 = none
#define SPIN_LOSS       3.5   // loss of angular speed; lower = the tail circles the head for longer

// ------------------------------------------------------------ Head and tail touching
#define REACH          46.0   // distance at which they let go of each other
#define TENSION     15000.0   // how firmly they hold together; lower = a gentler flick tears the tail off
#define RUB             7.0   // how fast the tail stops rolling around inside the head

// ------------------------------------------------------------ What BOUNCE changes: (when solid, when bouncy)
#define CATCH       MIX(180.0, 70.0)   // how hard the head stops the tail
#define HIT         MIX(0.0, 0.60)     // how much of the hit the head feels
#define DAMPING     MIX(1.0, 0.24)     // how quickly the head stops wobbling
#define SETTLE      MIX(8.0, 3.0)      // wobbles smaller than about this many pixels die out at once

// ------------------------------------------------------------ Fine tuning
#define HEAD_SPRING    30.0   // how fast the head springs back after a hit
#define HEAD_GIVE      26.0   // the furthest the head can bulge
#define HEAD_STRETCH    0.30  // how oval the head gets when it bulges that far
#define CORE           12.0   // softens gravity at the very center of the head
#define STEP            0.001 // the physics is calculated once per this much time

// ------------------------------------------------------------ Fullscreen windows
#define FADE_AFTER      1.2   // over a fullscreen window the bubble fades once the mouse has rested this long
#define GAMES "steam_app", "gamescope"   // window classes (how they begin) where it never shows in fullscreen
