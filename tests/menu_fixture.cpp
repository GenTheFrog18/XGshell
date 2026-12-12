#include <QApplication>
#include <QDialog>
#include <QMenu>
#include <QPushButton>

// Use native toolkit menus and their real X11 grabs on the remote display.
int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QPushButton button("Open menu");
    button.setWindowTitle("Test source");
    button.resize(320, 160);
    QMenu menu(&button);
    auto* nested = menu.addMenu("More");
    QDialog dialog(&button);
    dialog.setWindowTitle("Selected");
    dialog.resize(180, 100);
    nested->addAction("Select item", &dialog, &QDialog::open);
    QObject::connect(&button, &QPushButton::clicked, [&] {
        menu.popup(button.mapToGlobal(QPoint(button.width() - 10, 50)));
    });
    button.show();
    return app.exec();
}
