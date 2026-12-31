// Runs the "scene" lines of a bench scene file through the game's own parser (xn_scene.h), so a line it would refuse is
// found before the flight. Prints each refused line; exit 1 if there is one, 2 if the file cannot be read.
#include "../../include/xn_scene.h"
#include "../../include/xn_control.h"

int main(int argc, char **argv) {
  static XnScene s;
  static XnControl control;
  char line[1024];
  int bad = 0, n = 0;
  // Preflight pipes the scene in with "-". Keep the old file check unchanged.
  bool full = argc == 2 && !strcmp(argv[1], "-");
  FILE *f = full ? stdin : argc == 2 ? fopen(argv[1], "r") : NULL;
  if (!f) { fprintf(stderr, "scene_check: cannot read %s\n", argc == 2 ? argv[1] : "(no file)"); return 2; }
  while (fgets(line, sizeof line, f)) {
    n++;
    line[strcspn(line, "\r\n")] = 0;
    const char *t = line + strspn(line, " \t");
    unsigned max;
    int end = 0;
    XnCtlCmd cmd;
    if (full) {
      cmd = xnCtlParse(&control, line, 1);
      if (cmd.kind == XN_CTL_BAD) {
        printf("line %d: the game would refuse: %s\n", n, line);
        bad = 1;
      }
      if (cmd.kind == XN_CTL_QUIT) break;
      if (cmd.kind != XN_CTL_SCENE || !strcmp(cmd.text, "join")) continue;
      t = !strcmp(cmd.text, "roll") ? "play" : cmd.text;
    } else {
      if (strncmp(t, "scene ", 6)) continue;
      t += 6;
    }
    if (sscanf(t, "settle %u%n", &max, &end) == 1 && !t[end]) continue;   // xnative_control.inc takes this one itself
    s.gave[0] = 1;                                                          // here every function "gives" an entity, for "keep" and "carry"
    if (!xnSceneCommand(&s, t)) { printf("line %d: the game would refuse: %s\n", n, line); bad = 1; }
    s.job = XN_SC_IDLE;                                                     // the game finishes each job before the next line
  }
  fclose(f);
  return bad;
}
