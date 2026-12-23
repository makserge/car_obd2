/* SPDX-License-Identifier: Apache-2.0 - host tool: parses every scenario CSV (protocol/scenarios) with the mock_can parser. */
#include <stdio.h>
#include <stdlib.h>
#include "cn_mock_can.h"
static cn_scenario_t scn;
int main(int argc, char **argv)
{
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) { printf("cannot open %s\n", argv[i]); bad++; continue; }
        static char buf[65536];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        cn_scn_result_t r = cn_scn_parse(buf, n, &scn);
        printf("%s: err=%d line=%u rows=%u sig=%u\n", argv[i], (int)r.err, (unsigned)r.line, (unsigned)scn.n_rows, (unsigned)scn.n_sig);
        if (r.err != CN_SCN_OK) bad++;
    }
    return bad ? 1 : 0;
}
