/*
 * control_daemon.c
 *
 * This program runs a state machine based on input from a PIR sensor and
 * controls a servo motor. It uses cumulative HIGH time to validate motion.
 *
 * Dependencies: cJSON library (sudo apt-get install libcjson-dev)
 *
 * To Compile:
 * gcc -Wall -pthread -o control_daemon control_daemon.c -lpigpio -lrt -lcjson
 *
 * To Run (pigpio daemon must be running first):
 * sudo ./control_daemon
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pigpio.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <time.h>
#include <cjson/cJSON.h>

// --- Configuration ---
#define PIR_GPIO 17
#define SERVO_GPIO 12
#define IPC_PORT 8001
#define DEFAULT_CONFIG_FILE "config.json"

// --- State Machine Definition ---
typedef enum {
    STATE_IDLE,
    STATE_VALIDATING,
    STATE_WAIT_FOR_MOTION_END,
    STATE_MONITORING_MOTION,
    STATE_FINAL_WAIT,
    STATE_ACTION_MOVE_TO_STOP,
    STATE_ACTION_WAIT,
    STATE_ACTION_MOVE_TO_START
} SystemState;

const char* STATE_NAMES[] = {
    "IDLE", "VALIDATING", "WAIT_FOR_MOTION_END", "MONITORING_MOTION", "FINAL_WAIT",
    "ACTION_MOVE_TO_STOP", "ACTION_WAIT", "ACTION_MOVE_TO_START"
};

// --- Global Variables ---
volatile SystemState currentState = STATE_IDLE;
volatile uint32_t stateChangeTimestamp = 0;
volatile uint32_t cycle_start_tick = 0;
volatile uint32_t last_high_tick = 0; // Timestamp when pin last went HIGH
volatile uint64_t total_high_micros = 0; // Cumulative HIGH time in microseconds
int client_socket = -1;
pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;

// --- Configurable Timers & Servo Positions ---
volatile unsigned int VALIDATION_WINDOW_S = 7;
volatile unsigned int REQUIRED_HIGH_TIME_S = 7; // New setting for validation
volatile unsigned int MOTION_WINDOW_S = 45;
volatile unsigned int FINAL_WAIT_WINDOW_S = 120;
volatile unsigned int SERVO_ACTION_WAIT_S = 7;
volatile unsigned int START_PULSE_WIDTH = 1000;
volatile unsigned int STOP_PULSE_WIDTH = 2000;

// --- Function Prototypes ---
void broadcast_message(const char* message);
void broadcast_state_change();
void broadcast_gpio_status(int level);
void pir_alert_callback(int gpio, int level, uint32_t tick);
void* socket_thread_func(void* arg);
void load_configuration();
void handle_command(char* command);
const char* config_file_path();

// --- Main Application Logic ---
int main(int argc, char *argv[]) {
    int init_attempts = 0;
    while (gpioInitialise() < 0 && init_attempts < 10) {
        fprintf(stderr, "pigpio initialisation failed. Retrying in 3 seconds...\n");
        time_sleep(3);
        init_attempts++;
    }
    if (init_attempts >= 10) { return 1; }
    printf("pigpio initialised.\n");

    load_configuration();

    gpioSetMode(PIR_GPIO, PI_INPUT);
    gpioSetPullUpDown(PIR_GPIO, PI_PUD_DOWN);
    gpioSetAlertFunc(PIR_GPIO, pir_alert_callback);
    gpioServo(SERVO_GPIO, START_PULSE_WIDTH);

    pthread_t socket_thread;
    if (pthread_create(&socket_thread, NULL, socket_thread_func, NULL) != 0) {
        gpioTerminate();
        return 1;
    }
    
    printf("State machine running...\n");
    broadcast_state_change();

    while (1) {
        pthread_mutex_lock(&state_mutex);
        SystemState previousState = currentState;
        switch (currentState) {
            case STATE_VALIDATING:
                if (time_time() - stateChangeTimestamp > VALIDATION_WINDOW_S) {
                    uint64_t final_high_time = total_high_micros;
                    // If pin is still high, add the current duration to the total
                    if (last_high_tick != 0) {
                        final_high_time += (gpioTick() - last_high_tick);
                    }
                    
                    printf("Validation window ended. Total HIGH time: %.2f seconds.\n", final_high_time / 1000000.0);

                    if ((final_high_time / 1000000) >= REQUIRED_HIGH_TIME_S) {
                        printf("Motion validated. Moving to next state.\n");
                        currentState = STATE_WAIT_FOR_MOTION_END;
                    } else {
                        printf("Not enough HIGH time. Returning to IDLE.\n");
                        currentState = STATE_IDLE;
                    }
                    // Reset all validation counters
                    total_high_micros = 0;
                    last_high_tick = 0;
                    if(currentState == STATE_IDLE) cycle_start_tick = 0;
                }
                break;
            case STATE_WAIT_FOR_MOTION_END:
                if (gpioRead(PIR_GPIO) == 0) {
                    currentState = STATE_MONITORING_MOTION;
                    stateChangeTimestamp = time_time();
                }
                break;
            case STATE_MONITORING_MOTION:
                if (time_time() - stateChangeTimestamp > MOTION_WINDOW_S) {
                    currentState = STATE_FINAL_WAIT;
                    stateChangeTimestamp = time_time();
                }
                break;
            case STATE_FINAL_WAIT:
                if (time_time() - stateChangeTimestamp > FINAL_WAIT_WINDOW_S) {
                    currentState = STATE_ACTION_MOVE_TO_STOP;
                }
                break;
            case STATE_ACTION_MOVE_TO_STOP:
                gpioServo(SERVO_GPIO, STOP_PULSE_WIDTH);
                stateChangeTimestamp = time_time();
                currentState = STATE_ACTION_WAIT;
                break;
            case STATE_ACTION_WAIT:
                if (time_time() - stateChangeTimestamp > SERVO_ACTION_WAIT_S) {
                    currentState = STATE_ACTION_MOVE_TO_START;
                }
                break;
            case STATE_ACTION_MOVE_TO_START:
                gpioServo(SERVO_GPIO, START_PULSE_WIDTH);
                time_sleep(2);
                
                if (cycle_start_tick != 0) {
                    uint32_t duration_micros = gpioTick() - cycle_start_tick;
                    double duration_secs = duration_micros / 1000000.0;
                    char log_msg[128];
                    snprintf(log_msg, sizeof(log_msg), "{\"type\": \"event_log\", \"duration\": %.2f}\n", duration_secs);
                    broadcast_message(log_msg);
                }
                
                currentState = STATE_IDLE;
                cycle_start_tick = 0;
                break;
            case STATE_IDLE: break;
        }
        if (previousState != currentState) broadcast_state_change();
        pthread_mutex_unlock(&state_mutex);
        time_sleep(0.1);
    }
    gpioTerminate();
    return 0;
}

// --- Interrupt and State Logic ---
void pir_alert_callback(int gpio, int level, uint32_t tick) {
    broadcast_gpio_status(level);
    
    pthread_mutex_lock(&state_mutex);
    SystemState previousState = currentState;

    if (level == 1) { // Rising edge
        switch (currentState) {
            case STATE_IDLE:
                currentState = STATE_VALIDATING;
                stateChangeTimestamp = time_time(); // Start validation window timer
                cycle_start_tick = tick;
                last_high_tick = tick; // Start measuring HIGH duration
                total_high_micros = 0; // Reset cumulative time
                break;
            case STATE_VALIDATING:
                last_high_tick = tick; // Start a new HIGH measurement
                break;
            case STATE_MONITORING_MOTION:
                stateChangeTimestamp = time_time();
                break;
            case STATE_FINAL_WAIT:
                currentState = STATE_MONITORING_MOTION;
                stateChangeTimestamp = time_time();
                break;
            default: break;
        }
    } else { // Falling edge
        if (currentState == STATE_VALIDATING && last_high_tick != 0) {
            total_high_micros += (tick - last_high_tick);
            last_high_tick = 0; // Mark that the pin is now LOW
        }
    }
    
    if (previousState != currentState) broadcast_state_change();
    pthread_mutex_unlock(&state_mutex);
}

// --- Communication Logic ---
void broadcast_message(const char* message) {
    if (client_socket != -1) {
        if (send(client_socket, message, strlen(message), 0) < 0) {
            perror("Failed to send message");
            close(client_socket);
            client_socket = -1;
        }
    }
}

void broadcast_gpio_status(int level) {
    printf("GPIO Pin Status Change: Pin %d is now %s (State: %s)\n", PIR_GPIO, level == 1 ? "HIGH" : "LOW", STATE_NAMES[currentState]);
    char buffer[256];
    snprintf(buffer, sizeof(buffer), "{\"type\": \"gpio\", \"pin\": %d, \"level\": %d, \"state\": \"%s\"}\n", PIR_GPIO, level, STATE_NAMES[currentState]);
    broadcast_message(buffer);
}

void broadcast_state_change() {
    char buffer[256];
    snprintf(buffer, sizeof(buffer), "{\"type\": \"status\", \"state\": \"%s\"}\n", STATE_NAMES[currentState]);
    broadcast_message(buffer);
}

void* socket_thread_func(void* arg) {
    int server_fd; struct sockaddr_in address; int opt = 1; int addrlen = sizeof(address);
    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt));
    address.sin_family = AF_INET; address.sin_addr.s_addr = INADDR_ANY; address.sin_port = htons(IPC_PORT);
    bind(server_fd, (struct sockaddr *)&address, sizeof(address));
    listen(server_fd, 1);
    printf("IPC Server listening on port %d\n", IPC_PORT);

    while (1) {
        if ((client_socket = accept(server_fd, (struct sockaddr *)&address, (socklen_t*)&addrlen)) < 0) { continue; }
        printf("Web application connected.\n");
        pthread_mutex_lock(&state_mutex);
        broadcast_state_change();
        broadcast_gpio_status(gpioRead(PIR_GPIO));
        pthread_mutex_unlock(&state_mutex);

        char buffer[1024] = {0};
        while (read(client_socket, buffer, 1024) > 0) {
            handle_command(buffer);
            memset(buffer, 0, sizeof(buffer));
        }
        printf("Web application disconnected.\n");
        client_socket = -1;
    }
    return NULL;
}

void handle_command(char* command) {
    unsigned int val, req_high, motion, final, start, stop, pulse;
    if (sscanf(command, "SERVO %u", &pulse) == 1) {
        gpioServo(SERVO_GPIO, pulse);
    } 
    else if (sscanf(command, "SET %u %u %u %u %u %u", &val, &req_high, &motion, &final, &start, &stop) == 6) {
        pthread_mutex_lock(&state_mutex);
        VALIDATION_WINDOW_S = val;
        REQUIRED_HIGH_TIME_S = req_high;
        MOTION_WINDOW_S = motion;
        FINAL_WAIT_WINDOW_S = final;
        START_PULSE_WIDTH = start;
        STOP_PULSE_WIDTH = stop;
        pthread_mutex_unlock(&state_mutex);
        printf("Updated config: Timers=%u,%u,%u,%u | Servo=%u,%u\n", val, req_high, motion, final, start, stop);
    }
    else if (strcmp(command, "CYCLE\n") == 0) {
        pthread_mutex_lock(&state_mutex);
        cycle_start_tick = gpioTick(); 
        currentState = STATE_ACTION_MOVE_TO_STOP;
        pthread_mutex_unlock(&state_mutex);
    }
}

// --- Configuration File Logic ---
void load_configuration() {
    FILE *f = fopen(config_file_path(), "r");
    if (f == NULL) { return; }
    fseek(f, 0, SEEK_END); long length = ftell(f); fseek(f, 0, SEEK_SET);
    char *buffer = malloc(length + 1); fread(buffer, 1, length, f); fclose(f); buffer[length] = '\0';
    cJSON *json = cJSON_Parse(buffer);
    if (json == NULL) { free(buffer); return; }

    const cJSON *val = cJSON_GetObjectItemCaseSensitive(json, "validation_s");
    const cJSON *req_h = cJSON_GetObjectItemCaseSensitive(json, "required_high_s");
    const cJSON *mot = cJSON_GetObjectItemCaseSensitive(json, "motion_s");
    const cJSON *fin = cJSON_GetObjectItemCaseSensitive(json, "final_wait_s");
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(json, "start_pulse");
    const cJSON *stop = cJSON_GetObjectItemCaseSensitive(json, "stop_pulse");

    pthread_mutex_lock(&state_mutex);
    if (cJSON_IsNumber(val)) VALIDATION_WINDOW_S = val->valueint;
    if (cJSON_IsNumber(req_h)) REQUIRED_HIGH_TIME_S = req_h->valueint;
    if (cJSON_IsNumber(mot)) MOTION_WINDOW_S = mot->valueint;
    if (cJSON_IsNumber(fin)) FINAL_WAIT_WINDOW_S = fin->valueint;
    if (cJSON_IsNumber(start)) START_PULSE_WIDTH = start->valueint;
    if (cJSON_IsNumber(stop)) STOP_PULSE_WIDTH = stop->valueint;
    pthread_mutex_unlock(&state_mutex);

    cJSON_Delete(json);
    free(buffer);
}

const char* config_file_path() {
    const char *path = getenv("FLUSHER_CONFIG_FILE");
    return (path && path[0] != '\0') ? path : DEFAULT_CONFIG_FILE;
}
