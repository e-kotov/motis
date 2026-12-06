#include "motis_routing.h"

#include <stdio.h>
#include <stdlib.h>

int main(void) {
  printf("libmotis_routing version: %s\n", mr_version());
  mr_network* net = NULL;
  mr_status st = mr_open_network("/nonexistent/path/for/error/test", &net);
  if (st == MR_OK) {
    fprintf(stderr, "Expected error on nonexistent path\n");
    return 1;
  }
  printf("Expected error handled cleanly (code=%d): %s\n", (int)st,
         mr_last_error());
  return 0;
}
