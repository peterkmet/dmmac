/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"
#include "options.h"
#include <stdint.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    Options options;
    OptionsResult result = options_parse(argc, argv, &options);
    if (result == OPTIONS_HELP) {
        options_print_help(stdout);
        return 0;
    }
    if (result == OPTIONS_ERROR || !app_open(&options))
        return 1;
    int status = 0;
    for (int64_t frame = 0; options.frames < 0 || frame < options.frames; frame++) {
        AppFrame step = app_run_frame();
        if (step == APP_FRAME_FAILED)
            status = 1;
        if (step != APP_FRAME_NEXT)
            break;
    }
    app_close(); /* also after a failed frame: removes the control socket file and closes the log */
    return status;
}
