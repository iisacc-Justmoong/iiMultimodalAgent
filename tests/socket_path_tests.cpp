// Verify the same user-only Qt socket setup used by the local service.
// The caller owns the temporary directory and must remove it after this exits.
#include <QCoreApplication>
#include <QLocalServer>
#include <QDebug>

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (application.arguments().size() != 2)
        return 2;

    QLocalServer server;
    server.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server.listen(application.arguments().at(1))) {
        qCritical() << server.errorString();
        return 1;
    }
    return 0;
}
