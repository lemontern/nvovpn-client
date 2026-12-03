#ifndef SYSTEMSERVICE_H
#define SYSTEMSERVICE_H

#include <QCoreApplication>

#include "qtservice.h"

class LocalServer;

class SystemService : public QtService<QCoreApplication>
{

public:
    SystemService(int argc, char** argv);

protected:
    void start() override;
    void stop() override;
    // NvoVPN: после выхода из цикла событий служба снимает всё, что в ней поднято (см. systemservice.cpp).
    int executeApplication() override;

private:
    LocalServer* m_localServer = nullptr;
};

#endif // SYSTEMSERVICE_H
