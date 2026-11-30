#pragma once
#include "../platform/gamepad_reports.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace omega::play_test_input {
namespace fs=std::filesystem;
// Scripted input: "frames x y p10 p11 [rx ry]" per line (physical deflection,
// up +Y; rx/ry is the right stick for the camera look offset; then optional
// Cross and Triangle, then optional Square and R1 for --combat, then optional L1, then optional Circle,
// then optional D-pad Up, Down, Left and Right, all four together),
// then optional PAD: a raw pad 0 mask (C notation, e.g. 0x800 Start) ORed into the held buttons the pad
// driver reads (the in-game start menu, checkpoint 132f; needs --gui-overlay).
// A line "teleport X Y Z YAW" (host test convenience, not game behaviour) places the
// local player there before the next frame through the game's own Teleport Message
// (001bc4b0, mode 2), as the checkpoint revive does; YAW in degrees as --start.
// A line "waitpeer" (132ln5h12, LAN test convenience) gives no input until the other console's human is in
// the level (LanNetCore created its remote human), so two consoles' scripts line up whenever the joiner arrives.
// 132ln5h14 (LAN test conveniences): "waitleft" gives no input until that human has left again (its client quit);
// "quit" ends the play there, as --frames does (a host that outlives its joiner stops before its NPCs kill it).
// 133lt3 (LAN test convenience): "waitpeers N" gives no input until N other consoles' humans are present at once
// (four-client and rejoin runs: the host's script waits for every joiner, or for a new one after a loss).
struct ScriptStep{unsigned frames{};float x{},y{},p10{},p11{},rx{},ry{},cross{},triangle{},square{},r1{},l1{},circle{};
    std::array<float,4> dpad{};   // Up, Down, Left, Right (sp+fb0..fbc)
    std::uint32_t pad{};          // the PAD column (checkpoint 132f)
    std::optional<std::array<float,4>> teleport;
    std::optional<float> rise;    // 132ws9 "rise H" (port-only soak aid, tools\run_soak.ps1): the test teleport H above the player
    bool wait_peer{},wait_left{},quit{};
    bool wait_timer{};   // 133lt1 "waittimer" (LAN test convenience): no input until the global HUD timer +6c4 expired here
    // 134lt7 (PORT-ONLY LAN test conveniences): "waitbackpack" gives no input until a backpack lies within 1.5 m of the
    // other console's human (its pickup-menu drop at its feet); "tobackpack" places the local player on that backpack
    // (the test teleport, the heading kept) before the next frame.
    bool wait_backpack{},to_backpack{};
    unsigned wait_peers{};     // 133lt3 "waitpeers N"
    // 134eq1 (LAN test conveniences for the network level start's roster GuiEquipmentSetup): "waitready" gives no input
    // until every other roster player is ready (status 2) or the game has started; "waitstart" until the level start's
    // loadout is no longer pending (00572400 closed the roster); a line "R <input line>" is given only while the level
    // start is pending (a client loading into a game already started skips it).
    bool wait_ready{},wait_start{},roster_only{};};
// --dt-trace: one world dt per frame as the IEEE-754 bits in hex (for example
// 3d08a4b2, as read from the emulator's 005383d0), '#' comments allowed.
inline std::vector<float> read_dt_trace(const fs::path& path){
    std::ifstream in(path);if(!in)throw std::runtime_error("Cannot read dt trace");
    std::vector<float> out;std::string line;
    while(std::getline(in,line)){
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        if(line.empty()||line[0]=='#')continue;
        std::size_t used=0;const auto bits=std::stoul(line,&used,16);
        if(used!=line.size()||bits>0xffffffffUL)throw std::runtime_error("Invalid dt trace line: "+line);
        const float v=std::bit_cast<float>(static_cast<std::uint32_t>(bits));
        if(!(v>0.0F)||!std::isfinite(v))throw std::runtime_error("dt trace values must be positive: "+line);
        out.push_back(v);
    }
    if(out.empty())throw std::runtime_error("Empty dt trace");
    return out;
}
inline std::vector<ScriptStep> read_script(const fs::path& path){
    std::ifstream in(path);if(!in)throw std::runtime_error("Cannot read input script");
    std::vector<ScriptStep> steps;std::string line;
    while(std::getline(in,line)){
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        if(line.empty()||line[0]=='#')continue;
        std::istringstream fields(line);ScriptStep s;
        if(line.rfind("teleport",0)==0){
            std::string op;std::array<float,4> v{};fields>>op;
            for(auto& value:v)if(!(fields>>value))throw std::runtime_error("Script teleport needs X Y Z YAW: "+line);
            s.teleport=v;steps.push_back(s);continue;
        }
        if(line.rfind("rise ",0)==0){
            std::string op;float h=0;fields>>op;
            if(!(fields>>h)||!std::isfinite(h))throw std::runtime_error("Script rise needs a height: "+line);
            s.rise=h;steps.push_back(s);continue;
        }
        if(line=="waitpeer"){s.wait_peer=true;steps.push_back(s);continue;}
        if(line.rfind("waitpeers ",0)==0){
            std::string op;fields>>op;
            if(!(fields>>s.wait_peers)||s.wait_peers<1||s.wait_peers>3)throw std::runtime_error("Script waitpeers needs 1..3: "+line);
            steps.push_back(s);continue;
        }
        if(line=="waitleft"){s.wait_left=true;steps.push_back(s);continue;}
        if(line=="quit"){s.quit=true;steps.push_back(s);continue;}
        if(line=="waittimer"){s.wait_timer=true;steps.push_back(s);continue;}
        if(line=="waitbackpack"){s.wait_backpack=true;steps.push_back(s);continue;}
        if(line=="tobackpack"){s.to_backpack=true;steps.push_back(s);continue;}
        if(line=="waitready"){s.wait_ready=true;steps.push_back(s);continue;}
        if(line=="waitstart"){s.wait_start=true;steps.push_back(s);continue;}
        if(line.rfind("R ",0)==0){line=line.substr(2);fields=std::istringstream(line);s.roster_only=true;}
        if(!(fields>>s.frames>>s.x>>s.y>>s.p10>>s.p11)||s.frames>100000)throw std::runtime_error("Invalid input script line: "+line);
        if(fields>>s.rx){if(!(fields>>s.ry))throw std::runtime_error("Script right stick needs two values: "+line);
            if(fields>>s.cross){if(!(fields>>s.triangle))throw std::runtime_error("Script buttons need Cross and Triangle: "+line);
                if(fields>>s.square){if(!(fields>>s.r1))throw std::runtime_error("Script combat buttons need Square and R1: "+line);
                    if(fields>>s.l1){if(fields>>s.circle){
                        if(fields>>s.dpad[0]){if(!(fields>>s.dpad[1]>>s.dpad[2]>>s.dpad[3]))
                            throw std::runtime_error("Script D-pad needs Up, Down, Left and Right: "+line);
                            std::string mask;if(fields>>mask){std::size_t used=0;const auto v=std::stoul(mask,&used,0);
                                if(used!=mask.size()||v>0xffffUL)throw std::runtime_error("Script pad mask: "+line);s.pad=static_cast<std::uint32_t>(v);}}}}}}}
        steps.push_back(s);
    }
    return steps;
}

// --pilot (route authoring aid, not a game feature): after the --script prefix ends, closed-loop
// commands produce the pad input from the player's floor root, and --record writes every frame's
// input (and every teleport, the prefix's included) as a plain play script, which replays the same run
// without the pilot. Commands:
//   goto X Y [tolerance] [max_frames] [window]   turn toward (X, Y), walk until within tolerance (default 0.6)
//                                       or until a near pass starts to recede; a standing player starts
//                                       walking once the heading error is under window degrees (default 5;
//                                       carrying a body, the in-place turn steps are coarse: use about 25)
//   face H [tolerance]                  settle, then turn in place to heading H (degrees; direction
//                                       (-sin H, cos H)), within tolerance (default 8)
//   aimat N tolerance gain X Y Z        N frames in the aim view (L1) turned onto the point (X, Y, Z) as
//                                       aim does; Square for 2 frames when within tolerance, 28 apart.
//                                       A negative tolerance fires only on a frame whose aim-view probe
//                                       raised the headshot popup (00249c78: category 2, live object)
//   seek X Y MASK [N]                   walk toward (X, Y) until the found-ledge prompt has a bit of
//                                       MASK (decimal), then Triangle for N frames (default 1)
//   hold N x y p10 p11 rx ry cross triangle square r1 l1 [circle [up down left right [select [r3]]]]   raw input for N frames
//   wait N                              no input for N frames
//   waitframe F                         (checkpoint 134rf1) no input until the level frame F (at once when it has passed):
//                                       a closed-loop segment that ends early keeps the next segment on the route's timeline
//   waitcommand N                       (checkpoint 132pc1) no input until the CPU partner's command (coop_partner.hpp
//                                       CoopCommandRule) reports its action over, at most N frames
//   waitactive N ID                     (checkpoint 132ms4) no input until the NPC ID is present (activated by its
//                                       script), at most N frames
//   teleport X Y Z YAW                  the script "teleport" line (host test convenience); recorded as such
//   aim N TOLERANCE GAIN ID [ID...]     hold L1 (the manual aim view) for up to N frames, steer the right
//                                       stick (GAIN per degree) so the camera +50 forward row (row 1)
//                                       points at the head (eye node 14, 00188d80 subtarget 0) of the
//                                       nearest living listed --combat actor, and press Square on
//                                       alternate frames while both errors are within TOLERANCE degrees;
//                                       with one ID, done early once that actor's life state is 2 or 3;
//                                       with several, done early once every listed ID has been seen dead
//                                       (a spawned corpse, in this command or an earlier one); IDs are
//                                       read exactly (as doubles: spawn IDs exceed 2^24);
//                                       a negative ID -K names a friendly K: Square is held back while
//                                       its head is within 2 units of the line of fire; a negative
//                                       TOLERANCE fires only on headshot-popup frames, the stick leading by
//                                       the error's rate (as aimat) and starting past the pad's dead zone
//   hunt N TOLERANCE GAIN RANGE ID [ID...]   as aim, but while the target is farther than RANGE
//                                       (horizontal distance) release L1 and walk toward it (the aim
//                                       view does not walk); in range, aim as above. In both commands
//                                       L1 is re-pressed (3 frames released) when the pitch error stays
//                                       above 15 degrees for 45 frames (the view has left aim mode).
//                                       (Checkpoint 132ms3) TOLERANCE 0 fires with the R1 lock-on as clear does
//                                       (hunt only once in RANGE): no aim view, so no aim-view pitch limit. R1 is
//                                       held only while the body faces the target (25 degrees, 60 once held; the
//                                       body turns in place otherwise), and a lock on a living listed target is
//                                       followed instead of the nearest one (R1 then stays held and Square fires at it,
//                                       whatever the body's heading)
//   pickup RADIUS [BUDGET]               walk to the nearest dropped (dead NPC) backpack within RADIUS that
//                                       no pickup has reached yet, until within 1 unit (inside its hotbox,
//                                       where the walk-over 00254da0 runs); done when none is left, or
//                                       after BUDGET frames (default 600) without a stop
//   clear N TOLERANCE GAIN RADIUS [-ID...]   (checkpoint 132uk6) as aim (TOLERANCE 0: R1 lock-on fire instead, the body
//                                       turning to face the target, Square every 8 frames) at every living spawned
//                                       actor other than the player within RADIUS (horizontal; height within 30), in
//                                       the player's line of sight (head to head, the bullet's static world LOS) and
//                                       not listed as a friendly (-ID), nearest first. A target more than 30 degrees
//                                       off the body's heading is turned to with the body (faster than the aim view);
//                                       the fire tolerance is TOLERANCE capped at 1 unit off the head at the target's
//                                       range (at least half a unit). A target that took no damage from 20 presses is
//                                       passed over until the player has moved 15 units or the target 4 (out of its
//                                       cover); done when none is left, or after N frames
//   waitnear N ID X Y R                  (checkpoint 132uk6) wait until actor ID is within R (horizontal) of
//                                       (X, Y); the run stops after N frames
//   stalk N RANGE ID [STICK]            (checkpoint 132ms1) walk toward the --combat actor ID (stick forward
//                                       scaled by STICK, default 1) and, within RANGE (horizontal), press Square
//                                       for 2 frames every 12 (the melee trigger; from behind with a knife it is
//                                       the takedown); done once its life state is 2 or 3, stops the run after N
//   waitnpc N ID X0 Y0 X1 Y1            (checkpoint 132ms1) stand still until the --combat actor ID is inside the
//                                       horizontal rectangle X0..X1 by Y0..Y1 (to pass a patrol behind its back);
//                                       stops the run after N frames
//   strike N RANGE ID [PRESSES]           (checkpoint 132ms2) walk toward the --combat actor ID until within RANGE
//                                       (horizontal), turn the body onto it and press Square (no L1: the held melee
//                                       item's swing) for 2 frames, 30 apart; done PRESSES (default 1) presses and
//                                       30 frames later, when the actor is dead, or after N frames
//   waitbeam N ID HEIGHT                 (checkpoint 132ms2) wait until the kind-6 beam NIE ID (its world segment, as
//                                       0023a6f4 places it) passes at least HEIGHT above the player's feet at the
//                                       player's horizontal position, having been below it the frame before (an
//                                       upward crossing, so a wait begun near the top waits a cycle): a sweeping laser's crossing,
//                                       timed as a player watches it; the run stops after N frames
//   waitbeamrise N ID HEIGHT             (checkpoint 132ms2) as waitbeam, but done as soon as the beam is at least
//                                       HEIGHT above the feet and still rising (no crossing needed, so a wait begun
//                                       just after the crossing goes at once)
//   waitbeamoff N ID                     (checkpoint 132ms2) wait until the blinking beam NIE ID switches off (its
//                                       switch +dc on in the previous frame, off now); the run stops after N frames
//   waitbeamend N ID X Y R               (checkpoint 132ms2) wait until the beam NIE ID's start point (a swinging
//                                       laser's free end) comes within R of (X, Y) horizontally while approaching it
//                                       (closer than the previous frame); the run stops after N frames
//   hold's optional 18th value presses Select (checkpoint 132uk6).
//   Its optional 19th value presses R3 (manual reload through the normal pad path).
//   npcwatch R PERIOD                   (checkpoint 132ms8d) from now on, every PERIOD frames (0: off), print each
//                                       present --combat actor within R (horizontal) with its position, floor-root heading
//                                       (degrees, as the player's) and life state (takes no frame)
//   goto prints the player's position every 120 frames ("Pilot goto at frame").
//   In aim and hunt an ID may be gG: every actor generator G has spawned (spawn IDs depend on the
//   run's spawn order, and IDs above 2^24 are not exact as floats); a lone gG is done early once G
//   has spawned and none of its spawns is alive.
//   (Checkpoint 132ob11) An aim or hunt token cK (K > 0) passes over a target behind cover: one whose
//   health and armor did not change over K Square presses in tolerance is skipped for the nearest
//   other living listed target (and aimed at again when no other is left). Without cK every target
//   is kept until it dies.
//   (Checkpoint 132uk6e) An aim or hunt token uF aims F units above the head node (14), and sN
//   spaces the Square presses at least N frames apart (single shots whose recoil has settled).
//   (Checkpoint 132ms6) An aim or hunt token hK (K >= 0) holds still K frames after a kill with the R1
//   lock-on instead of 300 (h0: none; for waves whose spawns schedule no call on their AI). A token d
//   with listed IDs and gG ends the command once every listed ID is dead (the gG spawns are only
//   shot meanwhile, nearest first); with gG only (one or more), once any listed generator has spawned and
//   none of their spawns is alive (a straggler sweep between scripted targets). A token l fires only with
//   the lock's aim meter full (no unlocked shot at a target within 30 units: it goes the body's way level,
//   and a scoped weapon's rounds are scarce); lN (N > 0) does so only for a target N units away or more: a
//   nearer one (a straggler closing in, whose angular speed keeps the meter low) is fired at once locked,
//   or unlocked as without l. A token rN (N > 0) leaves out a gG spawn more than N units away (level), as
//   if not alive (turning the body to a far one walks it off its spot). A token v presses unlocked only at
//   a target within 3 units of the player's floor (not one on a ladder or the ground below a balcony, which
//   the level shot misses; an NPC's published position stands about 3.2 units above the player's on the
//   same floor). A token a (anchor) keeps the player on the spot the command started at: turning in place
//   to a target far off moves the body (behind a pillar, out of the lock's sight), so away more than 0.8
//   units without a lock held, the player walks back (to 0.3) before turning or firing again. It suits a
//   target in front (one at the player's back keeps the turn stepping the body off the spot: leave a out
//   there); a target within 30 units (the unlocked shot's range) is fought where the player stands.
//   A token tID (till) ends the command once the NPC ID is present (activated by its script, as waitactive),
//   so a wave's sweep hands over to a scripted target the wave's end brings on while the generators still
//   spawn. A token pN (N > 0, near first) makes the nearest listed target in the player's sight within N
//   units win over the R1 lock already held on another (a straggler closing in from behind while a far one
//   is locked).
// A goto, face or seek that runs past its frame budget stops the run with a message.
struct PilotCommand{std::string op;std::vector<float> args;std::vector<double> wide;std::string text;std::vector<std::uint32_t> generators;unsigned cover=0;float up=0;unsigned spacing=0;
    unsigned kill_hold=300;bool ids_done=false;bool lock_only=false;bool level_only=false;float generator_range=0;bool anchor=false;double until_active=0;float near_first=0;float lock_close=0;};   // wide: exact actor IDs (above 2^24)
inline std::vector<PilotCommand> read_pilot(const fs::path& path){
    std::ifstream in(path);if(!in)throw std::runtime_error("Cannot read pilot file");
    std::vector<PilotCommand> out;std::string line;
    while(std::getline(in,line)){
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        if(line.empty()||line[0]=='#')continue;
        std::istringstream f(line);PilotCommand c;c.text=line;f>>c.op;std::string token;
        while(f>>token){
            std::size_t used=0;
            try{
                if(token=="d"){c.ids_done=true;used=1;}
                else if(token=="l"){c.lock_only=true;used=1;}
                else if(token=="v"){c.level_only=true;used=1;}
                else if(token=="a"){c.anchor=true;used=1;}
                else if(token.size()>1&&token[0]=='l'){c.lock_only=true;c.lock_close=static_cast<float>(std::stod(token.substr(1),&used));++used;if(c.lock_close<=0)used=0;}
                else if(token.size()>1&&token[0]=='t'){c.until_active=std::stod(token.substr(1),&used);++used;if(c.until_active<=0)used=0;}
                else if(token.size()>1&&token[0]=='p'){c.near_first=static_cast<float>(std::stod(token.substr(1),&used));++used;if(c.near_first<=0)used=0;}
                else if(token.size()>1&&token[0]=='r'){c.generator_range=static_cast<float>(std::stod(token.substr(1),&used));++used;if(c.generator_range<=0)used=0;}
                else if(token.size()>1&&token[0]=='h'){c.kill_hold=static_cast<unsigned>(std::stoul(token.substr(1),&used));++used;}
                else if(token.size()>1&&token[0]=='g'){const auto g=std::stoul(token.substr(1),&used);++used;c.generators.push_back(static_cast<std::uint32_t>(g));}
                else if(token.size()>1&&token[0]=='c'){c.cover=static_cast<unsigned>(std::stoul(token.substr(1),&used));++used;if(c.cover==0)used=0;}
                else if(token.size()>1&&token[0]=='u'){c.up=std::stof(token.substr(1),&used);++used;}
                else if(token.size()>1&&token[0]=='s'){c.spacing=static_cast<unsigned>(std::stoul(token.substr(1),&used));++used;if(c.spacing==0)used=0;}
                else{const double v=std::stod(token,&used);c.args.push_back(static_cast<float>(v));c.wide.push_back(v);}
            }catch(const std::exception&){used=0;}
            if(used!=token.size())throw std::runtime_error("Pilot command arguments: "+line);
        }
        if((!c.generators.empty()||c.cover||c.up!=0||c.spacing||c.kill_hold!=300||c.ids_done||c.lock_only||c.level_only||c.anchor||c.generator_range>0||c.until_active>0||c.near_first>0)&&c.op!="aim"&&c.op!="hunt")throw std::runtime_error("Pilot command arguments: "+line);
        if(c.op!="goto"&&c.op!="face"&&c.op!="hold"&&c.op!="wait"&&c.op!="waitframe"&&c.op!="seek"&&c.op!="teleport"&&c.op!="aim"&&c.op!="hunt"&&c.op!="aimat"&&c.op!="pickup"&&c.op!="waitcommand"&&c.op!="waitactive"&&c.op!="clear"&&c.op!="waitnear"&&c.op!="stalk"&&c.op!="waitnpc"&&c.op!="npcwatch"&&c.op!="strike"&&c.op!="waitbeam"&&c.op!="waitbeamrise"&&c.op!="waitbeamoff"&&c.op!="waitbeamend"&&c.op!="waitpathed")throw std::runtime_error("Unknown pilot command: "+line);
        if(c.op=="clear"){c.cover=20;if(c.args.size()<4||std::any_of(c.args.begin()+4,c.args.end(),[](float v){return v>=0;}))throw std::runtime_error("Pilot command arguments: "+line);}
        if((c.op=="goto"&&c.args.size()<2)||(c.op=="aim"&&c.args.size()+c.generators.size()<4)||(c.op=="hunt"&&c.args.size()+c.generators.size()<5)||(c.op=="aimat"&&c.args.size()!=6)||(c.op=="waitnear"&&c.args.size()!=5)||(c.op=="waitpathed"&&c.args.size()!=2)||((c.op=="waitbeam"||c.op=="waitbeamrise")&&c.args.size()!=3)||(c.op=="waitbeamoff"&&c.args.size()!=2)||(c.op=="waitbeamend"&&c.args.size()!=5)||(c.op=="face"&&c.args.size()<1)||(c.op=="hold"&&c.args.size()!=12&&c.args.size()!=13&&c.args.size()!=17&&c.args.size()!=18&&c.args.size()!=19)||((c.op=="wait"||c.op=="waitframe"||c.op=="waitcommand")&&c.args.size()!=1)||(c.op=="waitactive"&&c.args.size()!=2)||
            (c.op=="seek"&&c.args.size()<3)||(c.op=="teleport"&&c.args.size()!=4)||(c.op=="pickup"&&c.args.empty())||(c.op=="stalk"&&c.args.size()!=3&&c.args.size()!=4)||(c.op=="waitnpc"&&c.args.size()!=6)||(c.op=="npcwatch"&&(c.args.size()!=2||c.args[1]<0))||(c.op=="strike"&&c.args.size()!=3&&c.args.size()!=4))
            throw std::runtime_error("Pilot command arguments: "+line);
        out.push_back(std::move(c));
    }
    return out;
}
// The value the recorded script will parse back (2 decimals), so a replay sees identical floats.
inline float pilot_quantize(float v){char buffer[32];std::snprintf(buffer,sizeof buffer,"%.2f",double(v));std::istringstream in(buffer);float out=0;in>>out;return out;}
struct PilotRecorder{
    std::ofstream out;std::string row;unsigned count=0;
    void add(const std::array<float,19>& v){
        char buffer[200];std::snprintf(buffer,sizeof buffer,"%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f",
            double(v[1]),double(v[2]),double(v[3]),double(v[4]),double(v[5]),double(v[6]),double(v[7]),double(v[8]),double(v[9]),double(v[10]),double(v[11]));
        // Circle as a 13th column only when it or the D-pad is pressed, the D-pad (14th..17th) only when
        // pressed, so recordings without them are unchanged. (Checkpoint 132ms4) Select as the script's PAD
        // column (18th), with Circle and the D-pad written before it. Preserve
        // R3 too, so a pilot's manual reload survives a recorded-input replay.
        const auto pad=(v[17]!=0.0F?ds2::select:0U)|(v[18]!=0.0F?ds2::r3:0U);
        const bool dpad=v[13]!=0.0F||v[14]!=0.0F||v[15]!=0.0F||v[16]!=0.0F||pad!=0;
        if(v[12]!=0.0F||dpad){const auto n=std::strlen(buffer);std::snprintf(buffer+n,sizeof buffer-n," %.2f",double(v[12]));}
        if(dpad){const auto n=std::strlen(buffer);
            std::snprintf(buffer+n,sizeof buffer-n," %.2f %.2f %.2f %.2f",double(v[13]),double(v[14]),double(v[15]),double(v[16]));}
        if(pad){const auto n=std::strlen(buffer);std::snprintf(buffer+n,sizeof buffer-n," 0x%x",static_cast<unsigned>(pad));}
        if(count&&row==buffer){++count;return;}
        flush();row=buffer;count=1;
    }
    void flush(){if(count&&out.is_open()){out<<count<<' '<<row<<'\n';out.flush();}count=0;}
    void teleport(const std::vector<float>& v){
        flush();
        if(out.is_open()){out<<"teleport "<<v[0]<<' '<<v[1]<<' '<<v[2]<<' '<<v[3]<<'\n';out.flush();}
    }
    ~PilotRecorder(){flush();}
};

} // namespace omega::play_test_input
