// Name the two ways a bench drives the engine, so it can run UCI commands without
// including the command loop that starts it.
//
// Both entries end in the loop's own dispatcher. A private path into the search could
// drift from the one a GUI uses, and a bench number would stop describing the engine.

#ifndef MCFISH_COMMAND_RUNNER_H
#define MCFISH_COMMAND_RUNNER_H

typedef struct {
    // Run one command line exactly as the loop would.
    void (*execute)(const char *line);

    // Run one `go ...` line without the processor and thread lines the loop prints
    // first. Upstream's bench calls Engine::go itself and prints neither.
    void (*go)(const char *line);
} CommandRunner;

#endif  // MCFISH_COMMAND_RUNNER_H
