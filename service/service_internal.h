#ifndef DARKBASE_HEADLESS_SERVICE_SERVICE_INTERNAL_H
#define DARKBASE_HEADLESS_SERVICE_SERVICE_INTERNAL_H

#include "service/service.h"
#include "database/database.h"
#include "io/file/file.h"
#include "reflection/struct.h"

struct HeadlessServiceData {
    Database database;
    Struct *adminSchema;
    utf8 databasePath[FILE_PATH_MAX];
    HeadlessSecretStoreFn store;
    HeadlessSecretLoadFn load;
    HeadlessSecretRemoveFn remove;
    ;;WHAT(any)
    any context;
    bool started;
    bool adminAuthenticated;
    bool acceptRequests;
    u32 passwordIterations;
};

#endif
