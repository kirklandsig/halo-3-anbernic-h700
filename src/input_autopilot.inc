// Test-run autopilot for controller 0 (tools/patch_arm64.py puts this into tu/blamlibxbox/input_xinput.cpp, called
// with each XInput state of controller 0 before the game reads it). Timed input scripts alone walked the player into
// water and rocks on the handheld; this steers from where the player actually is.
//
// HALO3_AUTOPILOT:
//   "hunt"            fight like a player: go for the nearest enemy AI in sight (else the nearest, within 60
//                     units), keep 6-10 units from it strafing from side to side, aim at it and fire in bursts; with
//                     no enemy in range, walk back to where the last one was (or stand). Out of sight, it looks
//                     where it walks, and walks around what is in the way (a rock, a tree: the line ahead is
//                     tested); stuck for a second anyway: a side step.
//   "x,y x,y ..."     walk the waypoints (world units, the ground plane) there and back again, fire when the script
//                     says (its buttons still apply); a waypoint it gets no closer to for 3 s is given up.
//   "patrol:D[:A]"    the same between where the player starts and D units ahead (turned A degrees to the left).
// The route starts again where the player is put (a teleport, a respawn). HALO3_AUTOPILOT_LOG=N logs the player
// every N updates (also without a route), and the route's events.
namespace {
enum e_autopilot_mode { k_autopilot_unread, k_autopilot_off, k_autopilot_log, k_autopilot_route, k_autopilot_hunt };
const float k_autopilot_eye = 0.6f;    // above the player's origin: where the line tests and the aim start
const float k_autopilot_target = 0.3f; // above an enemy's origin: what they aim at

struct s_autopilot {
    e_autopilot_mode mode;
    unsigned log_every, updates;
    float points[32][2];
    int count, target, step;
    float patrol, patrol_turn;
    float best;              // the closest the player got to the waypoint
    unsigned best_at;        // the update it got there
    float last[3];           // the player's position at the last update
    float moved_from[2];     // hunt: where the player was a second ago (stuck detection)
    unsigned moved_at, side_step_until;
    float side_step;         // +1 / -1: which way the next side step goes
    long enemy;              // hunt: the enemy unit (-1: none)
    bool enemy_visible;
    unsigned placed_at;      // the update the player was last put somewhere (lines are tested 3 s after)
    // the line tests run in the game tick (autopilot_ai_tick, after the AI's: a collision test from the input
    // update crashed in a BSP whose collision was not loaded); the input update uses their last answers
    unsigned ticks;
    float want_walk;         // the way the input update wanted to walk (radians)
    float walk_turn;         // the turn that clears 3 units ahead of it
    bool walking;
    bool seen;               // an enemy was targeted: last_seen holds where it last was
    float last_seen[2];
};
s_autopilot g_autopilot;

// (vsprintf: the port's, for the game's calling convention; sprintf would be the host's)
void autopilot_log(const char *format, ...)
{
    char line[256];
    va_list arguments;
    va_start(arguments, format);
    vsprintf(line, format, arguments);
    va_end(arguments);
    port_write_error(line);
}

float autopilot_wrap(float a)
{
    while (a > k_pi)
        a -= k_two_pi;
    while (a < -k_pi)
        a += k_two_pi;
    return a;
}

// The heading (radians) from `origin` to (x, y) on the ground plane, and its distance.
float autopilot_toward(const real_point3d &origin, float x, float y, float *distance)
{
    const float dx = x - origin.x, dy = y - origin.y;
    *distance = sqrtf(dx * dx + dy * dy);
    return atan2f(dy, dx);
}

// A stick axis from -1..1, past the game's dead zone.
short autopilot_axis(float v, float dead_zone)
{
    if (v > 1.0f)
        v = 1.0f;
    if (v < -1.0f)
        v = -1.0f;
    if (fabsf(v) < 0.02f)
        return 0;
    const float magnitude = dead_zone + (32767.0f - dead_zone) * fabsf(v);
    return (short)(v < 0.0f ? -magnitude : magnitude);
}

void autopilot_read()
{
    s_autopilot &a = g_autopilot;
    a.mode = k_autopilot_off;
    a.step = 1;
    a.enemy = -1;
    a.side_step = 1.0f;
    if (const char *v = getenv("HALO3_AUTOPILOT_LOG")) {
        a.log_every = (unsigned)strtoul(v, 0, 10);
        if (a.log_every != 0)
            a.mode = k_autopilot_log;
    }
    const char *route = getenv("HALO3_AUTOPILOT");
    if (route == 0 || *route == 0)
        return;
    if (strcmp(route, "hunt") == 0) {
        a.mode = k_autopilot_hunt;
        return;
    }
    if (strncmp(route, "patrol:", 7) == 0) {
        char *end = 0;
        a.patrol = (float)strtod(route + 7, &end);
        a.patrol_turn = end != 0 && *end == ':' ? (float)strtod(end + 1, 0) * k_degrees_to_radians : 0.0f;
        if (a.patrol > 0.0f)
            a.mode = k_autopilot_route;
        return;
    }
    const char *c = route;
    while (*c != 0 && a.count < 32) {
        char *end = 0;
        const float x = (float)strtod(c, &end);
        if (end == c || *end != ',')
            break;
        c = end + 1;
        const float y = (float)strtod(c, &end);
        if (end == c)
            break;
        a.points[a.count][0] = x;
        a.points[a.count][1] = y;
        a.count++;
        c = end;
        while (*c == ' ' || *c == ';')
            c++;
    }
    if (a.count != 0)
        a.mode = k_autopilot_route;
    autopilot_log("autopilot: %d waypoints\n", a.count);
}

// The unit if `index` is one the AI drives (0: none, gone, or not an AI's).
const unit_datum *autopilot_actor(long index)
{
    const unit_datum *unit = index != -1 ? (const unit_datum *)object_get_and_verify_type(index, 1u) : 0;
    return unit != 0 && unit->unit.actor_index != -1 ? unit : 0;
}

// The object's cluster (where the game keeps it).
s_cluster_reference autopilot_cluster(long object_index)
{
    return ((const object_datum *)object_get_and_verify_type(object_index, -1))->location.cluster_reference;
}

// Whether the line from `from` (in object0's cluster) to `to` (in object1's, or object0's for -1) is clear of the
// level: the AI's line-of-sight test (with its guards: both clusters' BSPs loaded, in sight of each other).
bool autopilot_clear(const real_point3d &from, const real_point3d &to, long object0, long object1)
{
    const s_cluster_reference a = autopilot_cluster(object0), b = autopilot_cluster(object1 != -1 ? object1 : object0);
    if (a.bsp_index < 0 || b.bsp_index < 0)
        return false;
    return ai_test_line_of_sight(&from, a, &to, b, 0, false, object0, object1, true, false, 0, 0) == 0;
}

real_point3d autopilot_eye(const real_point3d &origin)
{
    real_point3d eye = origin;
    eye.z += k_autopilot_eye;
    return eye;
}

// The enemy AI biped nearest to `origin` within 60 units that the player can see, else the nearest (-1: none). Line
// tests nearest first, up to the first clear one (each is a collision walk on the game thread).
long autopilot_nearest_enemy(long player_unit, e_game_team team, const real_point3d &origin, bool *visible)
{
    struct s_candidate {
        float distance;
        long index;
    } candidates[128];
    unsigned count = 0;
    c_object_iterator<object_datum> iterator;
    iterator.begin(1u, 0);
    while (iterator.next() && count < 128u) {
        const long index = iterator.get_index();
        const unit_datum *unit = autopilot_actor(index);
        if (unit == 0 || !game_team_is_enemy(unit->unit.team, team))
            continue;
        real_point3d p;
        object_get_origin(index, &p);
        const float dx = p.x - origin.x, dy = p.y - origin.y, dz = p.z - origin.z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (d >= 60.0f * 60.0f)
            continue;
        unsigned i = count++; // (sorted by distance, the first found first among equals)
        for (; i > 0 && candidates[i - 1].distance > d; i--)
            candidates[i] = candidates[i - 1];
        candidates[i].distance = d;
        candidates[i].index = index;
    }
    const real_point3d eye = autopilot_eye(origin);
    for (unsigned i = 0; i < count; i++) {
        real_point3d target;
        object_get_origin(candidates[i].index, &target);
        target.z += k_autopilot_target;
        if (autopilot_clear(eye, target, player_unit, candidates[i].index)) {
            *visible = true;
            return candidates[i].index;
        }
    }
    *visible = false;
    return count != 0 ? candidates[0].index : -1;
}

// The turn of `walk` (up to 90 degrees either way) that clears 3 units ahead, for walking around an obstacle.
float autopilot_around(const real_point3d &origin, float walk, long player_unit)
{
    const real_point3d eye = autopilot_eye(origin);
    static const float k_turns[] = { 0.0f, 0.6f, -0.6f, 1.2f, -1.2f, 1.57f, -1.57f };
    for (float turn : k_turns) {
        real_point3d ahead = eye;
        ahead.x += cosf(walk + turn) * 3.0f;
        ahead.y += sinf(walk + turn) * 3.0f;
        if (autopilot_clear(eye, ahead, player_unit, -1))
            return turn;
    }
    return 0.0f;
}

const unit_datum *autopilot_player(long *unit_index)
{
    if (!game_in_progress() || player_mapping_globals == 0 || player_data == 0)
        return 0;
    const long player_index = player_index_from_user_index(0);
    *unit_index = player_index != -1 ? player_get(player_index)->unit_index : -1;
    return *unit_index != -1 ? (const unit_datum *)object_get_and_verify_type(*unit_index, -1) : 0;
}
} // namespace

// After the AI's update in each game tick (patch_arm64.py: ai.cpp): hunt's line tests, the enemy to go for (every
// half second) and the way around what is ahead.
extern "C" void autopilot_ai_tick(void)
{
    s_autopilot &a = g_autopilot;
    long unit_index = -1;
    const unit_datum *unit = a.mode == k_autopilot_hunt ? autopilot_player(&unit_index) : 0;
    if (unit == 0 || a.updates - a.placed_at <= 90u)
        return;
    real_point3d origin;
    object_get_origin(unit_index, &origin);
    if (a.ticks++ % 15u == 0u || autopilot_actor(a.enemy) == 0) {
        const long enemy = autopilot_nearest_enemy(unit_index, unit->unit.team, origin, &a.enemy_visible);
        if (enemy != a.enemy && a.log_every != 0)
            autopilot_log("autopilot: enemy %lx%s\n", (unsigned long)enemy, a.enemy_visible ? " in sight" : "");
        a.enemy = enemy;
    }
    a.walk_turn = a.walking ? autopilot_around(origin, a.want_walk, unit_index) : 0.0f;
}

namespace {

// Sticks (and the trigger) that walk along `walk` (radians, world) at `speed` (0..1) and turn the view to `heading`
// (radians) and `pitch_target`.
void autopilot_drive(s_xinput_state *input, float yaw, float pitch, float walk, float speed, float heading,
                     float pitch_target)
{
    const float w = autopilot_wrap(walk - yaw), error = autopilot_wrap(heading - yaw);
    input->left_y = autopilot_axis(cosf(w) * speed, 7849.0f);
    input->left_x = autopilot_axis(-sinf(w) * speed, 7849.0f);
    input->right_x = autopilot_axis(-error * 0.875f, 8689.0f);
    input->right_y = autopilot_axis(pitch_target - pitch, 8689.0f);
}

void autopilot_hunt(s_autopilot &a, s_xinput_state *input, const real_point3d &origin, float yaw, float pitch,
                    bool log_due)
{
    if (autopilot_actor(a.enemy) == 0)
        a.enemy = -1; // (gone since the tick chose it)
    // stuck: under 0.3 units in a second: a side step for a second (taken only while walking), the other way next time
    const float mx = origin.x - a.moved_from[0], my = origin.y - a.moved_from[1];
    if (a.updates - a.moved_at >= 30u) {
        if (mx * mx + my * my < 0.3f * 0.3f && a.updates >= a.side_step_until + 30u) {
            a.side_step_until = a.updates + 30u;
            a.side_step = -a.side_step;
        }
        a.moved_from[0] = origin.x;
        a.moved_from[1] = origin.y;
        a.moved_at = a.updates;
    }
    float walk = yaw, speed = 0.0f, heading = yaw, pitch_target = -0.08f, distance = 0.0f;
    if (a.enemy != -1) {
        real_point3d p;
        object_get_origin(a.enemy, &p);
        heading = autopilot_toward(origin, p.x, p.y, &distance);
        pitch_target = atan2f(p.z + k_autopilot_target - autopilot_eye(origin).z, distance > 0.1f ? distance : 0.1f);
        a.seen = true;
        a.last_seen[0] = p.x;
        a.last_seen[1] = p.y;
        // in sight: closer than 6 back away, farther than 10 close in, between strafe (sides every 2 s); out of
        // sight: walk to it looking ahead
        const float side = (a.updates / 60u) % 2u == 0u ? k_half_pi : -k_half_pi;
        if (a.enemy_visible) {
            walk = distance > 10.0f ? heading : distance < 6.0f ? heading + k_pi : heading + side;
            speed = distance > 10.0f || distance < 6.0f ? 1.0f : 0.6f;
        } else {
            walk = heading;
            speed = 1.0f;
        }
        // fire in bursts (1.3 s of every 2) when aimed within ~6 degrees, in range
        const float aim_error = fabsf(autopilot_wrap(heading - yaw));
        if (a.enemy_visible && distance < 30.0f && aim_error < 0.1f && a.updates % 60u < 40u)
            input->right_trigger = 255;
    } else if (a.seen) {
        walk = heading = autopilot_toward(origin, a.last_seen[0], a.last_seen[1], &distance);
        speed = distance > 2.0f ? 1.0f : 0.0f;
    }
    a.walking = speed > 0.0f;
    a.want_walk = walk;
    if (a.walking) {
        walk += a.walk_turn;
        if (a.updates < a.side_step_until) {
            walk += a.side_step * k_half_pi;
            speed = 1.0f;
        }
    }
    if (!a.enemy_visible) { // out of sight: look where it walks, not at the rock between
        heading = walk;
        pitch_target = -0.08f;
    }
    autopilot_drive(input, yaw, pitch, walk, speed, heading, pitch_target);
    if (log_due)
        autopilot_log("autopilot: at %.2f %.2f %.2f yaw %.0f, enemy %lx %.1f away%s\n", origin.x, origin.y, origin.z,
                      yaw * k_radians_to_degrees, (unsigned long)a.enemy, distance, a.enemy_visible ? " in sight" : "");
}

void autopilot_route(s_autopilot &a, s_xinput_state *input, const real_point3d &origin, float yaw, float pitch,
                     bool log_due)
{
    if (a.count == 0) { // patrol: the route from where the player starts
        const float heading = yaw + a.patrol_turn;
        a.points[0][0] = origin.x;
        a.points[0][1] = origin.y;
        a.points[1][0] = origin.x + cosf(heading) * a.patrol;
        a.points[1][1] = origin.y + sinf(heading) * a.patrol;
        a.count = 2;
        a.target = 1;
        autopilot_log("autopilot: patrol (%.2f %.2f) - (%.2f %.2f)\n", a.points[0][0], a.points[0][1],
                      a.points[1][0], a.points[1][1]);
    }
    float distance;
    float heading = autopilot_toward(origin, a.points[a.target][0], a.points[a.target][1], &distance);
    if (a.best_at == 0 || distance < a.best - 0.05f) {
        a.best = distance;
        a.best_at = a.updates;
    }
    const bool stuck = a.updates - a.best_at > 90u;
    if (distance < 0.5f || stuck) {
        if (stuck)
            autopilot_log("autopilot: gave up waypoint %d (%.2f %.2f) %.2f away at (%.2f %.2f %.2f)\n", a.target,
                          a.points[a.target][0], a.points[a.target][1], distance, origin.x, origin.y, origin.z);
        if (a.count > 1) {
            if (a.target + a.step < 0 || a.target + a.step >= a.count)
                a.step = -a.step;
            a.target += a.step;
        }
        a.best_at = 0;
        heading = autopilot_toward(origin, a.points[a.target][0], a.points[a.target][1], &distance);
    }
    autopilot_drive(input, yaw, pitch, heading, 1.0f, heading, -0.08f);
    if (log_due)
        autopilot_log("autopilot: at %.2f %.2f %.2f yaw %.0f, waypoint %d %.2f away\n", origin.x, origin.y, origin.z,
                      yaw * k_radians_to_degrees, a.target, distance);
}

// Controller 0's state with the autopilot's sticks.
void autopilot_update(s_xinput_state *input)
{
    s_autopilot &a = g_autopilot;
    if (a.mode == k_autopilot_unread)
        autopilot_read();
    if (a.mode == k_autopilot_off)
        return;
    long unit_index = -1;
    const unit_datum *unit = autopilot_player(&unit_index);
    if (unit == 0)
        return;
    real_point3d origin;
    object_get_origin(unit_index, &origin);
    real_euler_angles2d aim;
    euler_angles2d_from_vector3d(&aim, &unit->unit.aiming_vector);
    const float yaw = aim.yaw, pitch = aim.pitch;
    a.updates++;
    const bool log_due = a.log_every != 0 && a.updates % a.log_every == 0;
    const float jx = origin.x - a.last[0], jy = origin.y - a.last[1], jz = origin.z - a.last[2];
    if (a.updates > 1 && jx * jx + jy * jy + jz * jz > 25.0f) { // put somewhere else: the route starts again
        autopilot_log("autopilot: moved to %.2f %.2f %.2f\n", origin.x, origin.y, origin.z);
        if (a.patrol > 0.0f)
            a.count = 0;
        a.best_at = 0;
        a.seen = false;
        a.placed_at = a.updates;
        a.enemy = -1;
        a.walk_turn = 0.0f;
    }
    a.last[0] = origin.x;
    a.last[1] = origin.y;
    a.last[2] = origin.z;
    if (a.mode == k_autopilot_hunt)
        autopilot_hunt(a, input, origin, yaw, pitch, log_due);
    else if (a.mode == k_autopilot_route)
        autopilot_route(a, input, origin, yaw, pitch, log_due);
    else if (log_due)
        autopilot_log("autopilot: at %.2f %.2f %.2f yaw %.0f pitch %.0f\n", origin.x, origin.y, origin.z,
                      yaw * k_radians_to_degrees, pitch * k_radians_to_degrees);
}
} // namespace
