// platformer mini-game

#include <conio.h>      // getch - keyboard input for DOS
#include <time.h>       // clock functions for animation timing
#include <stdio.h>      // standard I/O functions
#include <stdlib.h>     // rand, srand functions for randomness
#include <string.h>     // strcmp, memcpy, memset

#include "gfx.h"        // utility functions
#include "img_cmn.h"    // image loading functions
#include "img_gfx.h"    // img_set_palette, img_draw
#include "vga.h"        // VGA graphics functions
#include "spr.h"        // sprite library functions
#include "txt.h"        // text rendering
#include "pbd.h"        // physics simulation
#include "wav.h"        // WAV file loading
#include "sfx.h"        // sound effects
#include "sbr.h"        // Sound Blaster driver
#include "sfx_dbl.h"    // double-buffered audio streaming
#include "spk.h"        // PC speaker helper

// BSS/heap padding to keep DMA buffer entirely within a single 64 KB page,
// which prevents potential glitches in background music playback through
// the Sound Blaster compatible hardware and double-buffered IRQ-driven
// streaming.
// Size may need adjustment after code changes.
static int padding[750];

// screen
#define SCREEN_BUFFER_SIZE  64000 // VGA-13H graphics mode
#define FRAME_TIME          0.016f

// key codes
#define ENTER_KEY   13
#define ESC_KEY     27
#define SPACE_KEY   32
#define KEY_UP      72
#define KEY_DOWN    80
#define KEY_LEFT    75
#define KEY_RIGHT   77

// colors
#define COLOR_PLATFORM      150
#define COLOR_EXIT_TEXT     83

// PC speaker
#define BUZZ_FREQUENCY      200
#define BUZZ_DURATION       10

// game constants
#define GAME_PLATFORM_COUNT 7
#define GAME_ENEMY_COUNT    3
#define GAME_IMPULSE        150.0f
#define GAME_MAX_VEL_X      80.0f
#define GAME_MAX_VEL_Y      150.0f
#define GAME_JUMP_COOLDOWN  1000
#define VELOCITY_THRESHOLD  5.0f
#define GROUNDED_DELAY_MS   50
#define PLAYER_JUMP_MULT    0.85f
#define PLAYER_MOVE_MULT    0.4f

// projectile constants
#define PROJECTILE_SPEED_MULT   1.0f
#define PROJECTILE_SPEED        (GAME_MAX_VEL_X * PROJECTILE_SPEED_MULT)
#define PROJECTILE_SIZE         2
#define PROJECTILE_COLOR        83
#define STUN_DURATION_MS        3000

// platform/wall definition
typedef struct {
    int x, y;               // center position (pixels)
    int half_w, half_h;     // half-extents (pixels)
} platform_def_t;

// game state
typedef enum {
    GAME_PLAYING,
    GAME_OVER,
    GAME_WIN
} state_t;

// input result
typedef enum {
    INPUT_NONE,
    INPUT_QUIT,
    INPUT_RESTART
} input_result_t;

// enemy data
typedef struct {
    float x, y;             // current position
    float min_x, max_x;     // oscillation bounds
    float speed;            // movement speed
    int direction;          // 1 = right, -1 = left
    clock_t stun_end_time;  // when stun wears off (0 = not stunned)
} enemy_t;

// player state
typedef struct {
    clock_t last_jump_time;
    clock_t grounded_since;
    int is_grounded;
    int facing_right;
    int key_locked_up;
    int key_locked_left;
    int key_locked_right;
} player_state_t;

// projectile state
typedef struct {
    pbd_rigidbody *body;    // cached body pointer
    int active;             // whether projectile is in flight
    int direction;          // 1 = right, -1 = left
} projectile_state_t;

// game context - holds all game state
typedef struct {
    // graphics resources
    spr_t *player_sprite_right;
    spr_t *player_sprite_left;
    spr_t *enemy_sprite;
    unsigned char *background;
    unsigned char *back_buffer;

    // audio resources
    wav_t *music;
    int audio_initialized;
    int audio_enabled;       // stream is currently playing

    // physics
    pbd_state_t *physics;
    int wall_bodies[GAME_PLATFORM_COUNT];
    int player_id;          // player body id used to select/render player sprites

    // game objects
    enemy_t enemies[GAME_ENEMY_COUNT];
    float exit_x, exit_y;
    float player_start_x, player_start_y;

    // collision radii
    float player_radius;
    float enemy_radius;
    float exit_radius;

    // state
    state_t state;
    player_state_t player;
    projectile_state_t projectile;
    int frame;
    clock_t start_time;
} context_t;

// level data
static const platform_def_t g_platforms[GAME_PLATFORM_COUNT] = {
    {160, 199, 160,   1},   // floor
    {160,   1, 160,   1},   // ceiling
    {  1, 100,   1, 100},   // left wall
    {319, 100,   1, 100},   // right wall
    { 80, 160,  40,   2},   // bottom-left platform
    {160, 110,  40,   2},   // middle platform
    {240,  60,  40,   2}    // top-right platform
};

// draw filled rectangle into buffer (clipped to screen)
static void draw_filled_rect(unsigned char *buffer, int x, int y,
                             int half_w, int half_h, unsigned char color) {
    int left = x - half_w;
    int top = y - half_h;
    int right = left + half_w * 2;
    int bottom = top + half_h * 2;
    int row, clipped_w;

    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > 320) right = 320;
    if (bottom > 200) bottom = 200;

    clipped_w = right - left;
    if (clipped_w > 0) {
        for (row = top; row < bottom; row++) {
            memset(buffer + (unsigned long)row * 320UL + left, color, clipped_w);
        }
    }
}

// check circle-circle collision
static int check_collision(float x1, float y1, float r1,
                           float x2, float y2, float r2) {
    float dx = x2 - x1;
    float dy = y2 - y1;
    float dist_sq = dx * dx + dy * dy;
    float radius_sum = r1 + r2;
    return dist_sq < (radius_sum * radius_sum);
}

// initialize enemy on a platform
static void initialize_enemy(enemy_t *enemy, const platform_def_t *platform,
                       int sprite_height, int sprite_width,
                       float speed, int direction) {
    enemy->x = (float)platform->x;
    enemy->y = (float)(platform->y - platform->half_h - sprite_height / 2 - 2);
    enemy->min_x = (float)(platform->x - platform->half_w + sprite_width / 2);
    enemy->max_x = (float)(platform->x + platform->half_w - sprite_width / 2);
    enemy->speed = speed;
    enemy->direction = direction;
    enemy->stun_end_time = 0;
}

// update enemy position (oscillate on platform)
static void update_enemy(enemy_t *enemy, float dt) {
    enemy->x += enemy->speed * enemy->direction * dt;
    if (enemy->x >= enemy->max_x) {
        enemy->x = enemy->max_x;
        enemy->direction = -1;
    } else if (enemy->x <= enemy->min_x) {
        enemy->x = enemy->min_x;
        enemy->direction = 1;
    }
}

// play sound effect through PC speaker
static void play_death_sound(void) {
    spk_play_tone(100, 100);
}

static void play_win_sound(void) {
    spk_play_tone(800, 50);
    spk_play_tone(1000, 50);
    spk_play_tone(1200, 100);
}

static int initialize(context_t *ctx) {
    img_t *image;
    sbr_config_t sb_config;

    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        return 0;
    }
    vga_set_vsync_state(1);
    if (!spr_initialize(VGA_13H)) {
        vga_deinitialize();
        return 0;
    }
    if (!txt_initialize(VGA_13H)) {
        spr_deinitialize();
        vga_deinitialize();
        return 0;
    }
    spk_initialize();

    // load background
    image = img_load_from_file("RES/BIG-D.BMP", 0, 0, 0, 0);
    if (!image) {
        printf("Failed to load background image\n");
        return 0;
    }
    img_set_palette(image, VGA_13H);
    img_draw(image, VGA_13H);
    img_free(image);

    ctx->back_buffer = vga_get_back_buffer();

    // initialize audio
    ctx->audio_initialized = 0;
    ctx->audio_enabled = 0;
    ctx->music = NULL;

    if (sbr_detect_device(&sb_config)) {
        if (sbr_initialize(&sb_config)) {
            ctx->music = wav_load_from_file("RES/8_22_S.WAV");
            if (ctx->music) {
                if (sfx_dbl_initialize(ctx->music, SFX_BUFFER_8KB)) {
                    ctx->audio_initialized = 1;
                    sfx_dbl_set_looping(1);
                }
            }
        }
    }

    // Load the shared character image once. Sprite creation copies and
    // converts the pixels, so the enemy and both player facings can all be
    // built before releasing the source image.
    image = img_load_from_file("RES/SPR2.BMP", 0, 0, 0, 0);
    if (!image) {
        printf("Failed to load character sprites\n");
        return 0;
    }
    ctx->player_sprite_right = spr_create_from_image(image, 0);
    ctx->enemy_sprite = spr_create_from_image(image, SPR_OPAQUE);
    if (!ctx->player_sprite_right || !ctx->enemy_sprite) {
        img_free(image);
        printf("Failed to create character sprites\n");
        return 0;
    }
    img_flip(image, 1, 0);
    ctx->player_sprite_left = spr_create_from_image(image, 0);
    img_free(image);
    if (!ctx->player_sprite_left) {
        printf("Failed to create character sprites\n");
        return 0;
    }

    // set collision radii
    ctx->player_radius = (float)(ctx->player_sprite_right->width / 2);
    ctx->enemy_radius = (float)(ctx->enemy_sprite->width / 2);
    ctx->exit_radius = 12.0f;

    // initialize physics
    {
        pbd_config_t config;
        pbd_body_desc wall_body;
        pbd_collider_desc wall_collider;
        int i;

        pbd_get_default_config(&config);
        config.max_bodies = 2 + GAME_PLATFORM_COUNT; // player + projectile + platforms
        config.max_colliders = 2 + GAME_PLATFORM_COUNT;
        config.max_contacts = 32;
        config.solver_iterations = 4;
        config.fixed_time_step = FRAME_TIME;
        config.gravity.x = 0.0f;
        config.gravity.y = 150.0f;

        ctx->physics = pbd_initialize(&config);
        if (!ctx->physics) {
            printf("Failed to initialize physics\n");
            return 0;
        }

        // create static platforms
        memset(&wall_body, 0, sizeof(wall_body));
        wall_body.mass = 0.0f;
        wall_body.flags = PBD_BODY_STATIC;
        wall_body.friction_static = 0.8f;
        wall_body.friction_dynamic = 0.6f;

        wall_collider.type = PBD_COLLIDER_RECT;
        wall_collider.offset.x = 0.0f;
        wall_collider.offset.y = 0.0f;

        for (i = 0; i < GAME_PLATFORM_COUNT; i++) {
            wall_body.position.x = (float)g_platforms[i].x;
            wall_body.position.y = (float)g_platforms[i].y;
            wall_collider.shape.rect.scale.x = (float)g_platforms[i].half_w;
            wall_collider.shape.rect.scale.y = (float)g_platforms[i].half_h;

            ctx->wall_bodies[i] = pbd_create_body(ctx->physics, &wall_body, &wall_collider);

            draw_filled_rect(ctx->back_buffer, g_platforms[i].x, g_platforms[i].y,
                             g_platforms[i].half_w, g_platforms[i].half_h,
                             COLOR_PLATFORM);
        }

        // capture background with platforms
        ctx->background = (unsigned char *)malloc(SCREEN_BUFFER_SIZE);
        if (!ctx->background) return 0;
        memcpy(ctx->background, ctx->back_buffer, SCREEN_BUFFER_SIZE);

        // create projectile body (allocated once, reused)
        {
            pbd_body_desc proj_body;
            pbd_collider_desc proj_collider;

            memset(&proj_body, 0, sizeof(proj_body));
            proj_body.position.x = -100.0f; // start off-screen
            proj_body.position.y = -100.0f;
            proj_body.velocity.x = 0.0f;
            proj_body.velocity.y = 0.0f;
            proj_body.mass = 0.5f;
            proj_body.restitution = 0.0f;
            proj_body.friction_static = 0.3f;
            proj_body.friction_dynamic = 0.2f;
            proj_body.flags = PBD_BODY_DYNAMIC;

            proj_collider.type = PBD_COLLIDER_RECT;
            proj_collider.offset.x = 0.0f;
            proj_collider.offset.y = 0.0f;
            proj_collider.shape.rect.scale.x = (float)PROJECTILE_SIZE;
            proj_collider.shape.rect.scale.y = (float)PROJECTILE_SIZE;

            {
                int body_id = pbd_create_body(ctx->physics, &proj_body, &proj_collider);
                ctx->projectile.body = pbd_get_body(ctx->physics, body_id);
            }
            ctx->projectile.active = 0;
            ctx->projectile.direction = 1;
            // keep physics body active but off-screen
            // use ctx->projectile.active for visibility
        }
    }

    // initialize level
    {
        int eh = ctx->enemy_sprite->height;
        int ew = ctx->enemy_sprite->width;

        ctx->player_start_x = 40.0f;
        ctx->player_start_y = 180.0f;
        ctx->exit_x = 290.0f;
        ctx->exit_y = 25.0f;

        // initialize enemies on game platforms (indices 4, 5, 6)
        initialize_enemy(&ctx->enemies[0], &g_platforms[4], eh, ew, 20.0f,  1);
        initialize_enemy(&ctx->enemies[1], &g_platforms[5], eh, ew, 30.0f, -1);
        initialize_enemy(&ctx->enemies[2], &g_platforms[6], eh, ew, 25.0f,  1);
    }

    return 1;
}

// create/reset player for new game
static void reset_player(context_t *ctx) {
    int i;
    pbd_body_desc body;
    pbd_collider_desc collider;

    memset(&body, 0, sizeof(body));
    body.position.x = ctx->player_start_x;
    body.position.y = ctx->player_start_y;
    body.velocity.x = 0.0f;
    body.velocity.y = 0.0f;
    body.mass = 1.0f;
    body.restitution = 0.2f;
    body.friction_static = 0.5f;
    body.friction_dynamic = 0.5f;
    body.flags = PBD_BODY_DYNAMIC;

    collider.type = PBD_COLLIDER_CIRCLE;
    collider.offset.x = 0.0f;
    collider.offset.y = 0.0f;
    collider.shape.circle.radius = ctx->player_radius;

    ctx->player_id = pbd_create_body(ctx->physics, &body, &collider);

    // reset enemies
    for (i = 0; i < GAME_ENEMY_COUNT; i++) {
        ctx->enemies[i].x = (float)g_platforms[i + 4].x;
        ctx->enemies[i].direction = 1;
        ctx->enemies[i].stun_end_time = 0;
    }

    // reset projectile (keep physics body active, just move off-screen)
    ctx->projectile.active = 0;
    ctx->projectile.body->position.x = -100.0f;
    ctx->projectile.body->position.y = -100.0f;
    ctx->projectile.body->velocity.x = 0.0f;
    ctx->projectile.body->velocity.y = 0.0f;

    // reset player state
    ctx->player.last_jump_time = 0;
    ctx->player.grounded_since = 0;
    ctx->player.is_grounded = 1;
    ctx->player.facing_right = 1;
    ctx->player.key_locked_up = 0;
    ctx->player.key_locked_left = 0;
    ctx->player.key_locked_right = 0;

    ctx->state = GAME_PLAYING;
    ctx->frame = 0;
    ctx->start_time = clock();
}

// handle all input, returns action to take
static input_result_t handle_input(context_t *ctx) {
    player_state_t *ps = &ctx->player;
    pbd_rigidbody *player;
    int key;

    if (!kbhit()) {
        ps->key_locked_up = 0;
        ps->key_locked_left = 0;
        ps->key_locked_right = 0;
        return INPUT_NONE;
    }

    key = getch();
    if (key == ESC_KEY) return INPUT_QUIT;

    if (ctx->state != GAME_PLAYING) {
        if (key == ENTER_KEY) return INPUT_RESTART;
        return INPUT_NONE;
    }

    player = pbd_get_body(ctx->physics, ctx->player_id);
    if (!player || !player->active) return INPUT_NONE;

    // handle space key for firing projectile
    if (key == SPACE_KEY) {
        if (!ctx->projectile.active) {
            pbd_rigidbody *proj = ctx->projectile.body;
            // fire from player center in facing direction
            proj->position.x = player->position.x;
            proj->position.y = player->position.y;
            ctx->projectile.direction = ps->facing_right ? 1 : -1;
            proj->velocity.x = PROJECTILE_SPEED * ctx->projectile.direction + player->velocity.x * 0.5f;
            proj->velocity.y = -50.0f + player->velocity.y * 0.5f;
            ctx->projectile.active = 1;
            spk_play_tone(BUZZ_FREQUENCY, BUZZ_DURATION); // reuse the same "hit" sound for projectile firing
        }
        return INPUT_NONE;
    }

    // handle arrow keys (prefixed by 0 or 0xE0)
    if (key != 0 && key != 0xE0) return INPUT_NONE;

    key = getch();
    switch (key) {
        case KEY_UP:
            if (!ps->key_locked_up && ps->is_grounded &&
                (clock() - ps->last_jump_time) * 1000L / CLOCKS_PER_SEC >= GAME_JUMP_COOLDOWN) {
                if (player->velocity.y > -GAME_MAX_VEL_Y) {
                    player->velocity.y -= GAME_IMPULSE * PLAYER_JUMP_MULT;
                    if (player->velocity.y <= -GAME_MAX_VEL_Y) {
                        player->velocity.y = -GAME_MAX_VEL_Y;
                        ps->key_locked_up = 1;
                    }
                    ps->is_grounded = 0;
                    ps->grounded_since = 0;
                } else {
                    ps->key_locked_up = 1;
                }
                ps->last_jump_time = clock();
            }
            break;

        case KEY_LEFT:
            if (!ps->key_locked_left && player->velocity.x > -GAME_MAX_VEL_X) {
                player->velocity.x -= GAME_IMPULSE * PLAYER_MOVE_MULT;
                if (player->velocity.x <= -GAME_MAX_VEL_X) {
                    player->velocity.x = -GAME_MAX_VEL_X;
                    ps->key_locked_left = 1;
                }
            } else if (player->velocity.x <= -GAME_MAX_VEL_X) {
                ps->key_locked_left = 1;
            }
            break;

        case KEY_RIGHT:
            if (!ps->key_locked_right && player->velocity.x < GAME_MAX_VEL_X) {
                player->velocity.x += GAME_IMPULSE * PLAYER_MOVE_MULT;
                if (player->velocity.x >= GAME_MAX_VEL_X) {
                    player->velocity.x = GAME_MAX_VEL_X;
                    ps->key_locked_right = 1;
                }
            } else if (player->velocity.x >= GAME_MAX_VEL_X) {
                ps->key_locked_right = 1;
            }
            break;
    }

    return INPUT_NONE;
}

// update game logic
static void update(context_t *ctx, float dt) {
    pbd_rigidbody *player;
    player_state_t *ps = &ctx->player;
    int i;

    if (ctx->state != GAME_PLAYING) return;

    // update enemies, skip movement while stunned
    for (i = 0; i < GAME_ENEMY_COUNT; i++) {
        if (ctx->enemies[i].stun_end_time > 0) {
            if (clock() >= ctx->enemies[i].stun_end_time) {
                ctx->enemies[i].stun_end_time = 0; // stun wore off
            }
        } else {
            update_enemy(&ctx->enemies[i], dt);
        }
    }

    // run physics
    pbd_step(ctx->physics, dt);

    // update projectile
    if (ctx->projectile.active) {
        pbd_rigidbody *proj = ctx->projectile.body;
        int should_deactivate = 0;
        float proj_radius = (float)PROJECTILE_SIZE;

        // check if projectile went off-screen or hit walls
        if (ctx->projectile.body->position.x < 5.0f || proj->position.x > 315.0f ||
            proj->position.y < 5.0f || proj->position.y > 195.0f) {
            should_deactivate = 1;
        }

        // check collision with platforms (skip boundary walls indices 0-3)
        for (i = 4; i < GAME_PLATFORM_COUNT && !should_deactivate; i++) {
            float platform_x = (float)g_platforms[i].x;
            float platform_y = (float)g_platforms[i].y;
            float platform_hw = (float)g_platforms[i].half_w;
            float platform_hh = (float)g_platforms[i].half_h;

            // simple AABB vs circle check
            if (proj->position.x + proj_radius > platform_x - platform_hw &&
                proj->position.x - proj_radius < platform_x + platform_hw &&
                proj->position.y + proj_radius > platform_y - platform_hh &&
                proj->position.y - proj_radius < platform_y + platform_hh) {
                should_deactivate = 1;
            }
        }

        // check collision with enemies
        for (i = 0; i < GAME_ENEMY_COUNT && !should_deactivate; i++) {
            if (check_collision(proj->position.x, proj->position.y, proj_radius,
                               ctx->enemies[i].x, ctx->enemies[i].y, ctx->enemy_radius)) {
                // stun enemy for 3 seconds
                ctx->enemies[i].stun_end_time = clock() +
                    (clock_t)(STUN_DURATION_MS * CLOCKS_PER_SEC / 1000L);
                should_deactivate = 1;
                spk_play_tone(BUZZ_FREQUENCY, BUZZ_DURATION); // "hit" sound
            }
        }

        if (should_deactivate) {
            // hide projectile (keep physics body active, just move off-screen)
            ctx->projectile.active = 0;
            proj->position.x = -100.0f;
            proj->position.y = -100.0f;
            proj->velocity.x = 0.0f;
            proj->velocity.y = 0.0f;
        }
    }

    // update player state
    player = pbd_get_body(ctx->physics, ctx->player_id);
    if (!player || !player->active) return;

    // update grounded state based on velocity
    if (player->velocity.y >= -VELOCITY_THRESHOLD &&
        player->velocity.y <= VELOCITY_THRESHOLD) {
        if (ps->grounded_since == 0) {
            ps->grounded_since = clock();
        } else if ((clock() - ps->grounded_since) * 1000L / CLOCKS_PER_SEC >= GROUNDED_DELAY_MS) {
            ps->is_grounded = 1;
        }
    } else {
        ps->grounded_since = 0;
        ps->is_grounded = 0;
    }

    // check enemy collisions
    for (i = 0; i < GAME_ENEMY_COUNT; i++) {
        if (check_collision(player->position.x, player->position.y, ctx->player_radius,
                           ctx->enemies[i].x, ctx->enemies[i].y, ctx->enemy_radius)) {
            ctx->state = GAME_OVER;
            if (ctx->audio_enabled) sfx_dbl_stream_stop();
            ctx->audio_enabled = 0;
            play_death_sound();
            return;
        }
    }

    // check exit collision
    if (check_collision(player->position.x, player->position.y, ctx->player_radius,
                       ctx->exit_x, ctx->exit_y, ctx->exit_radius)) {
        ctx->state = GAME_WIN;
        if (ctx->audio_enabled) sfx_dbl_stream_stop();
        ctx->audio_enabled = 0;
        play_win_sound();
    }
}

// render game frame
static void render(context_t *ctx) {
    pbd_rigidbody *player;
    int i;

    // restore background
    memcpy(ctx->back_buffer, ctx->background, SCREEN_BUFFER_SIZE);

    // draw exit
    txt_draw_string("EXIT", (int)ctx->exit_x, (int)ctx->exit_y - 4,
                    COLOR_EXIT_TEXT, 0, TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);

    // draw enemies
    for (i = 0; i < GAME_ENEMY_COUNT; i++) {
        spr_draw(ctx->enemy_sprite,
                 (int)ctx->enemies[i].x, (int)ctx->enemies[i].y,
                 SPR_FLAG_CLIP);
    }

    // draw player
    player = pbd_get_body(ctx->physics, ctx->player_id);
    if (player && player->active) {
        int px = (int)(player->position.x + 0.5f);
        int py = (int)(player->position.y + 0.5f);

        // update facing direction
        if (player->velocity.x > VELOCITY_THRESHOLD) {
            ctx->player.facing_right = 1;
        } else if (player->velocity.x < -VELOCITY_THRESHOLD) {
            ctx->player.facing_right = 0;
        }

        spr_draw(ctx->player.facing_right ? ctx->player_sprite_right : ctx->player_sprite_left,
                 px, py, SPR_FLAG_CLIP);
    }

    // draw projectile
    if (ctx->projectile.active) {
        pbd_rigidbody *proj = ctx->projectile.body;
        int proj_x = (int)(proj->position.x + 0.5f);
        int proj_y = (int)(proj->position.y + 0.5f);
        draw_filled_rect(ctx->back_buffer, proj_x, proj_y,
                         PROJECTILE_SIZE, PROJECTILE_SIZE, PROJECTILE_COLOR);
    }

    // draw game state messages
    if (ctx->state == GAME_OVER) {
        txt_draw_string("GAME OVER", 160, 90, COLOR_PLATFORM, 0,
                        TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);
        txt_draw_string("Press ENTER to restart", 160, 105, COLOR_PLATFORM, 0,
                        TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);
    } else if (ctx->state == GAME_WIN) {
        txt_draw_string("LEVEL COMPLETE!", 160, 90, COLOR_PLATFORM, 0,
                        TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);
        txt_draw_string("Press ENTER to restart", 160, 105, COLOR_PLATFORM, 0,
                        TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);
    }

    vga_flip_buffers();
    ctx->frame++;
}

// cleanup all game resources
static void deinitialize(context_t *ctx) {
    nosound();
    spk_disable();

    if (ctx->audio_initialized) sfx_dbl_deinitialize();
    if (ctx->music) wav_free(ctx->music);
    if (sbr_device.config.is_initialized) sbr_deinitialize();

    if (ctx->physics) pbd_deinitialize(ctx->physics);
    if (ctx->player_sprite_right) spr_free(ctx->player_sprite_right);
    if (ctx->player_sprite_left) spr_free(ctx->player_sprite_left);
    if (ctx->enemy_sprite) spr_free(ctx->enemy_sprite);
    if (ctx->background) free(ctx->background);

    txt_deinitialize();
    spr_deinitialize();
    vga_deinitialize();
}

int main(int argc, char **argv) {
    context_t ctx;
    int running = 1;
    input_result_t input;

    printf("Platformer mini-game\n\n"
        "Gameplay:\n"
        " - navigate the level to avoid enemies and reach the exit\n\n"
        "Controls keys:\n"
        "- up arrow: jump\n"
        "- left/right arrow: move\n"
        "- spacebar: fire projectile (stuns enemies for 3 seconds)\n"
        "- escape: exit the game\n\n"
        "Systems under test:\n"
        "- vga library\n"
        "- image library\n"
        "- sprite library\n"
        "- text library\n"
        "- wav file loading library\n"
        "- pbd physics simulation library\n"
        "- digital sound effects library\n"
        "  - Sound Blaster library\n"
        "    - double buffered streaming playback library (music)\n"
        "  - PC speaker library (sound effects)\n"
        "(Press any key to continue...)\n");
    getch();

    memset(&ctx, 0, sizeof(ctx));

    // initialize
    if (!initialize(&ctx)) {
        deinitialize(&ctx);
        printf("Failed to initialize game.\n");
        return 1;
    }

    // main game loop
    while (running) {
        reset_player(&ctx);

        // All initialization and per-round reset work is complete before DMA
        // starts. An explicit new round is the only music retry point.
        ctx.audio_enabled = sfx_dbl_stream_start();

        // play until game over, win, or quit
        while (running) {

            if (ctx.audio_enabled && !sfx_dbl_stream_is_active()) {
                ctx.audio_enabled = 0;
            }

            input = handle_input(&ctx);

            if (input == INPUT_QUIT) {
                running = 0;
                break;
            }

            if (input == INPUT_RESTART && ctx.state != GAME_PLAYING) {
                pbd_remove_body(ctx.physics, ctx.player_id);
                break; // restart outer loop
            }

            update(&ctx, FRAME_TIME);
            
            // split the audio service interval around rendering
            if (ctx.audio_enabled && !sfx_dbl_stream_is_active()) {
                ctx.audio_enabled = 0;
            }
            
            render(&ctx);
        }
    }

    deinitialize(&ctx);

    return 0;
}
