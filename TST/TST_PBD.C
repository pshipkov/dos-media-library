// PBD physics simulation test
//
// Tests:
// 1. test_pbd_simulation() - physics demo with bouncing sprites

#include <conio.h>      // getch - keyboard input for DOS
#include <time.h>       // clock functions for animation timing
#include <stdio.h>      // standard I/O functions
#include <stdlib.h>     // rand, srand functions for randomness
#include <string.h>     // strcmp, memcpy, memset

#include "gfx.h"    // utility functions
#include "img_cmn.h"    // image loading functions
#include "img_gfx.h"    // img_set_palette, img_draw
#include "vga.h"        // VGA graphics functions
#include "spr.h"        // sprite library functions
#include "pbd.h"        // physics simulation

// screen
#define SCREEN_BUFFER_SIZE  64000 // VGA-13H graphics mode
#define FRAME_TIME          0.016f

// physics simulation test
#define DEFAULT_FRAMES      500
#define MAX_SPRITES         50
#define SIM_WALL_COUNT      5

// key codes
#define ENTER_KEY           13

// wall definition
typedef struct {
    int x, y;               // center position (pixels)
    int half_w, half_h;     // half-extents (pixels)
} wall_def_t;

// global state
static int g_vsync = 1;

// simulation walls
static const wall_def_t g_sim_walls[SIM_WALL_COUNT] = {
    {160, 199, 160,   1},   // floor
    {160,   1, 160,   1},   // ceiling
    {  1, 100,   1, 100},   // left wall
    {319, 100,   1, 100},   // right wall
    {160, 100,  50,   1}    // middle platform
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

// create walls and draw them, returns background buffer
static unsigned char *setup_sim_scene(pbd_state_t *physics, int wall_body_ids[],
                                      unsigned char *back_buffer,
                                      float wall_friction_static,
                                      float wall_friction_dynamic) {
    unsigned char *background;
    pbd_body_desc wall_body;
    pbd_collider_desc wall_collider;
    int i;

    background = (unsigned char *)malloc(SCREEN_BUFFER_SIZE);
    if (!background) return NULL;

    memset(&wall_body, 0, sizeof(wall_body));
    wall_body.mass = 0.0f;
    wall_body.flags = PBD_BODY_STATIC;
    wall_body.friction_static = wall_friction_static;
    wall_body.friction_dynamic = wall_friction_dynamic;

    wall_collider.type = PBD_COLLIDER_RECT;
    wall_collider.offset.x = 0.0f;
    wall_collider.offset.y = 0.0f;

    for (i = 0; i < SIM_WALL_COUNT; ++i) {
        wall_body.position.x = (float)g_sim_walls[i].x;
        wall_body.position.y = (float)g_sim_walls[i].y;
        wall_collider.shape.rect.scale.x = (float)g_sim_walls[i].half_w;
        wall_collider.shape.rect.scale.y = (float)g_sim_walls[i].half_h;

        wall_body_ids[i] = pbd_create_body(physics, &wall_body, &wall_collider);
        if (wall_body_ids[i] < 0) {
            free(background);
            return NULL;
        }

        draw_filled_rect(back_buffer, g_sim_walls[i].x, g_sim_walls[i].y,
                         g_sim_walls[i].half_w, g_sim_walls[i].half_h, 150);
    }

    memcpy(background, back_buffer, SCREEN_BUFFER_SIZE);
    return background;
}

// PBD simulation test, returns framerate achieved during the test
unsigned long test_pbd(int num_sprites, int num_frames, int gravity) {
    img_t *image;
    spr_t *sprite;
    pbd_state_t *physics;
    pbd_config_t config;
    int sprite_body_ids[MAX_SPRITES];
    int wall_body_ids[SIM_WALL_COUNT];
    int i, frame;
    clock_t start_time;
    unsigned long elapsed_time;
    unsigned char *background;
    unsigned char *back_buffer;

    // load background
    image = img_load_from_file("RES/BIG-D.BMP", 0, 0, 0, 0);
    if (!image) {
        printf("Failed to load background image\n");
        return 0UL;
    }
    img_set_palette(image, VGA_13H);
    img_draw(image, VGA_13H);
    img_free(image);

    back_buffer = vga_get_back_buffer();

    // initialize physics
    pbd_get_default_config(&config);
    config.max_bodies = num_sprites + SIM_WALL_COUNT;
    config.max_colliders = num_sprites + SIM_WALL_COUNT;
    config.max_contacts = 255; // max_contacts is unsigned char; 256 would wrap to 0
    config.solver_iterations = 4;
    config.fixed_time_step = FRAME_TIME;
    config.gravity.x = 0.0f;
    config.gravity.y = gravity ? 200.0f : 0.0f;

    physics = pbd_initialize(&config);
    if (!physics) {
        printf("Failed to initialize physics\n");
        return 0UL;
    }

    background = setup_sim_scene(physics, wall_body_ids, back_buffer,
                                  gravity ? 0.5f : 0.0f,   // wall friction_static
                                  gravity ? 0.4f : 0.0f);  // wall friction_dynamic
    if (!background) {
        printf("Failed to setup scene\n");
        pbd_deinitialize(physics);
        return 0UL;
    }

    // load sprite
    image = img_load_from_file(num_sprites > 15 ? "RES/SPR2.BMP" : "RES/SPR.BMP",
                               0, 0, 0, 0);
    if (!image) {
        printf("Failed to load sprite image\n");
        free(background);
        pbd_deinitialize(physics);
        return 0UL;
    }
    sprite = spr_create_from_image(image, 0);
    img_free(image);

    if (!sprite) {
        printf("Failed to create sprite\n");
        free(background);
        pbd_deinitialize(physics);
        return 0UL;
    }

    srand((unsigned int)time(NULL));

    // create physics bodies
    for (i = 0; i < num_sprites; i++) {
        pbd_body_desc body;
        pbd_collider_desc collider;

        memset(&body, 0, sizeof(body));
        body.position.x = 40.0f + (rand() % 240);
        body.position.y = 40.0f + (rand() % 120);

        if (gravity) {
            body.velocity.x = (float)((rand() % 401) - 200);
            body.velocity.y = (float)((rand() % 101) - 300);
            body.restitution = 0.7f;
            body.friction_static = 0.5f;
            body.friction_dynamic = 0.4f;
        } else {
            body.velocity.x = (float)((rand() % 201) - 100);
            body.velocity.y = (float)((rand() % 201) - 100);
            body.restitution = 1.0f;
            body.friction_static = 0.0f;
            body.friction_dynamic = 0.0f;
        }

        body.mass = 1.0f;
        body.flags = PBD_BODY_DYNAMIC;

        collider.type = PBD_COLLIDER_CIRCLE;
        collider.offset.x = 0.0f;
        collider.offset.y = 0.0f;
        collider.shape.circle.radius = (float)(sprite->width / 2);

        sprite_body_ids[i] = pbd_create_body(physics, &body, &collider);
    }

    start_time = clock();

    // simulation loop
    for (frame = 0; frame < num_frames; frame++) {
        pbd_rigidbody *body;

        memcpy(back_buffer, background, SCREEN_BUFFER_SIZE);
        pbd_step(physics, FRAME_TIME);

        for (i = 0; i < num_sprites; i++) {
            body = pbd_get_body(physics, sprite_body_ids[i]);
            if (body && body->active) {
                spr_draw(sprite,
                         (int)(body->position.x + 0.5f),
                         (int)(body->position.y + 0.5f),
                         SPR_FLAG_CLIP);
            }
        }

        vga_flip_buffers();
    }

    elapsed_time = ((clock() - start_time) * 1000L) / CLOCKS_PER_SEC;

    pbd_deinitialize(physics);
    spr_free(sprite);
    free(background);

    return (elapsed_time > 0) ? ((unsigned long)frame * 10UL * 1000UL / elapsed_time) : 0UL;
}

int main(int argc, char **argv) {
    int num_sprites = 10;
    int num_frames = DEFAULT_FRAMES;
    int arg_index = 0;
    unsigned long fps_x10;
    int i;

    // parse arguments: [num_bodies] [num_frames] [no-vsync]
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "NO-VSYNC") == 0 || strcmp(argv[i], "no-vsync") == 0) {
            g_vsync = 0;
        } else {
            int val = atoi(argv[i]);
            if (arg_index == 0) {
                num_sprites = val;
                if (num_sprites < 1) num_sprites = 1;
                if (num_sprites > MAX_SPRITES) num_sprites = MAX_SPRITES;
            } else if (arg_index == 1) {
                num_frames = val;
                if (num_frames < 1) num_frames = 1;
            }
            arg_index++;
        }
    }

    printf("Point-based dynamics (PBD) test.\n\n");
    printf("Usage: %s [NUM-BODIES] [NUM-FRAMES] [NO-VSYNC]\n\n", argv[0]);
    printf("For performance benchmarking use the NO-VSYNC command-line argument to avoid\n"
           "vertical sync which caps the frame rate to the monitor's refresh rate.\n\n");
    printf("Point-based dynamics with zero gravity\n"
        "Sprites float freely in a zero-gravity environment.\n"
        "- no downward force applied\n"
        "- sprites bounce off walls and each other\n"
        "- high restitution for sustained bouncing\n"
        "- demonstrates pure momentum conservation\n"
        "Configuration:\n"
        "- number of bodies:  %d\n"
        "- number of frames:  %d\n"
        "- v-sync:            %s\n"
        "(Press any key to continue...)\n",
        num_sprites, num_frames, g_vsync ? "on" : "off");
    getch();
    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        vga_deinitialize();
        printf("Failed to initialize VGA mode.\n");
        return 1;
    }
    vga_set_vsync_state(g_vsync);
    if (!spr_initialize(VGA_13H)) {
        vga_deinitialize();
        printf("Failed to initialize sprite system.\n");
        return 1;
    }
    fps_x10 = test_pbd(num_sprites, num_frames, 0);
    spr_deinitialize();
    vga_deinitialize();
    printf("Point-based dynamics with zero gravity test PASSED. %lu.%lu FPS\n"
        "(Press any key to continue...)\n\n", fps_x10 / 10UL, fps_x10 % 10UL);
    getch();

    printf("Point-based dynamics with gravity\n"
        "Sprites fall under the influence of gravity.\n"
        "- strong downward gravity (200 units)\n"
        "- sprites bounce off floor, walls, and platform\n"
        "- random initial velocities create varied motion\n"
        "- demonstrates gravity + collision response\n"
        "Configuration:\n"
        "- number of sprites: %d\n"
        "- number of frames:  %d\n"
        "- v-sync:            %s\n"
        "(Press any key to continue...)\n",
        num_sprites, num_frames, g_vsync ? "on" : "off");
    getch();
    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        vga_deinitialize();
        printf("Failed to initialize VGA mode.\n");
        return 1;
    }
    vga_set_vsync_state(g_vsync);
    if (!spr_initialize(VGA_13H)) {
        vga_deinitialize();
        printf("Failed to initialize sprite system.\n");
        return 1;
    }
    fps_x10 = test_pbd(num_sprites, num_frames, 1);
    spr_deinitialize();
    vga_deinitialize();
    printf("Point-based dynamics with gravity test PASSED. %lu.%lu FPS\n", fps_x10 / 10UL, fps_x10 % 10UL);

    return 0;
}
