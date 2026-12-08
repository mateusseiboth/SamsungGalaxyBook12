/*
 *      main.c                  (C) 2022-2023, Aurélien Croc (AP²C)
 *
 *   This program is free software; you can redistribute it and/or modify it under
 *   the terms of the GNU General Public License as published by the Free Software
 *   Foundation; version 2 of the License.
 * 
 *   This program is distributed in the hope that it will be useful, but WITHOUT
 *   ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 *   FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 *   details.
 *   
 *   You should have received a copy of the GNU General Public License along with
 *   this program; If not, see <http://www.gnu.org/licenses/>.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include "brightness.h"
#include "dpAux.h"

#define AUX_PATH_FORMAT "/dev/drm_dp_aux%d"
#define AUX_PATH_MAX 8
#define BACKLIGHT_PATH "/sys/class/backlight/intel_backlight"
#define BRIGHTNESS_PATH BACKLIGHT_PATH "/brightness"
#define MAX_BRIGHTNESS_PATH BACKLIGHT_PATH "/max_brightness"

static char auxPath[64] = "/dev/drm_dp_aux0";

struct {
    pthread_mutex_t         lock;
    displayBrightness_t*    dp;
    aux_t                   aux;
    int                     maxBrightness;
} sigData;

/*
LOCK = threading.Lock()
def handler(aux, displayInfo, cc5State, maxBrightness):
    if not LOCK.acquire(blocking=False) :
        return

    try :
        with open(BRIGHTNESS_PATH) as infile:
            brightness = int(infile.readline())
            infile.close()
            aux.reopen()
            sendParaAux(aux)
            setBrightness(aux, displayInfo, cc5State, int(brightness * 101 / maxBrightness))
    except Exception as e:
        print('exception: %s' % e)
    finally:
        LOCK.release()
*/

void sigIOHandler(int unused)
{
    FILE *handle;

    // Try to get the mutex
    if (pthread_mutex_trylock(&sigData.lock) != 0)
        return;

    // Get the current brightness
    if ((handle = fopen(BRIGHTNESS_PATH, "r")) != NULL) {
        char buffer[256];
        int brightness;

        // Read the current brightness
        fgets((char *)&buffer, sizeof(buffer), handle);
        fclose(handle);
        brightness = strtol((char *)&buffer, (char **)NULL, 10);

        // Reopen the AUX device (in case of leaving power sleep mode)
        dpAuxClose(sigData.aux);
        sigData.aux = dpAuxOpen(auxPath);
        accessParaAuxRegs(sigData.aux);

        // Set the new brightness
        setBrightness(sigData.aux, sigData.dp, 
            brightness * 101 / sigData.maxBrightness);
    }
    pthread_mutex_unlock(&sigData.lock);
}

static int readBrightness(void)
{
    char buffer[256];
    FILE *handle;

    if ((handle = fopen(BRIGHTNESS_PATH, "r")) == NULL)
        return -1;
    if (fgets(buffer, sizeof(buffer), handle) == NULL) {
        fclose(handle);
        return -1;
    }
    fclose(handle);
    return strtol(buffer, NULL, 10);
}

/*
 * Android's Lights HAL (and the composer) write the backlight's brightness file; sysfs does not
 * notify anybody of that, so the file is polled. A gap between two rounds longer than the sleep
 * means the computer was suspended: the panel forgot its settings.
 */
void watch(aux_t aux, displayBrightness_t *dp, int colorProfile)
{
    int brightness, lastBrightness = -1;
    time_t lastTS, newTS;
    char buffer[256];
    FILE *handle;

    // Get the maximum brightness value
    if ((handle = fopen(MAX_BRIGHTNESS_PATH, "r")) == NULL) {
        fprintf(stderr, "Error while opening " MAX_BRIGHTNESS_PATH "\n");
        return;
    }
    fgets((char *)&buffer, sizeof(buffer), handle);
    fclose(handle);

    // Prepare the signal data
    pthread_mutex_init(&sigData.lock, NULL);
    sigData.dp = dp;
    sigData.aux = aux;
    sigData.maxBrightness = strtol((char *)&buffer, (char **)NULL, 10);
    if (sigData.maxBrightness <= 0) {
        fprintf(stderr, "Invalid maximum brightness\n");
        return;
    }

    sigIOHandler(0);
    setColorProfile(sigData.aux, dp, colorProfile);

    lastTS = time(NULL);
    while (1) {
        usleep(200000);
        newTS = time(NULL);
        brightness = readBrightness();
        if (newTS - lastTS > 4) {
            // Back from the power sleep state: set the brightness and the color profile again
            sigIOHandler(0);
            setColorProfile(sigData.aux, dp, colorProfile);
        } else if (brightness >= 0 && brightness != lastBrightness) {
            sigIOHandler(0);
        }
        if (brightness >= 0)
            lastBrightness = brightness;
        lastTS = newTS;
    }
}

/* The DP AUX channel of the panel is the one that answers the display's own handshake. */
static displayBrightness_t *findPanel(aux_t *aux, int colorProfile)
{
    displayBrightness_t *dp;

    for (int i=0; i < AUX_PATH_MAX; i++) {
        snprintf(auxPath, sizeof(auxPath), AUX_PATH_FORMAT, i);
        if (!(*aux = dpAuxOpen(auxPath)))
            continue;
        if ((dp = initBrightness(*aux, colorProfile)))
            return dp;
        dpAuxClose(*aux);
    }
    return NULL;
}

int main(int argc, char** argv)
{
    int brightness, colorProfile=3;
    displayBrightness_t* dp;
    aux_t aux;

    // Check arguments
    if (argc < 2) {
        printf("Usage: %s watch | <brightness> [<color profile>]\n", argv[0]);
        printf("     watch: listening for sys brightness changes and update "
            "the screen brightness accordingly\n");
        printf("     brightness: the brightness value between 1 and 101\n");
        printf("     color profile: the color profile to use between 0 and 6 "
            "[3 by default]\n");
        return 0;
    }
    
    // Open the DP AUX channel of the panel
    if (!(dp = findPanel(&aux, colorProfile))) {
        fprintf(stderr, "Cannot initialize the display\n");
        return 2;
    }

    // Extract the color profile
    if (argc == 3)
        colorProfile = strtol(argv[2], (char **)NULL, 10);

    // Check whether the program has to watch for brightness update
    if (!strcmp(argv[1], "watch")) {
        watch(aux, dp, colorProfile);
        free(dp);
        dpAuxClose(aux);
        return 0;
    }

    // Otherwise set the brightness
    brightness = strtol(argv[1], (char **)NULL, 10);
    setColorProfile(aux, dp, colorProfile);
    setBrightness(aux, dp, brightness);


    free(dp);
    dpAuxClose(aux);

    return 0;
}


/* vim: set expandtab tabstop=4 shiftwidth=4 smarttab tw=80 cin fenc=utf8 : */

