/* A library that is small and really leaves memory on dlclose. NUMBER makes each one different. */
int probe_data = NUMBER;
int probe_function(int x) { return x + 1 + 0 * probe_data; }
