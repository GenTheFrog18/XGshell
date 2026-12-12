"""Optional GTK 3 counterpart to the Qt SSH menu fixture."""
import gi

gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, Gdk

window = Gtk.Window(title="Test source")
window.set_default_size(320, 160)
window.connect("destroy", Gtk.main_quit)
button = Gtk.Button(label="Open menu")
window.add(button)
menu = Gtk.Menu()
nested = Gtk.Menu()
more = Gtk.MenuItem(label="More")
more.set_submenu(nested)
menu.append(more)
item = Gtk.MenuItem(label="Select item")
nested.append(item)
menu.attach_to_widget(button, None)


def select(_):
    dialog = Gtk.Dialog(title="Selected", transient_for=window, modal=True)
    dialog.set_default_size(180, 100)
    dialog.connect("response", lambda widget, response: widget.destroy())
    dialog.show_all()


def popup(_):
    menu.popup_at_widget(button, Gdk.Gravity.EAST, Gdk.Gravity.WEST, Gtk.get_current_event())


button.connect("clicked", popup)
item.connect("activate", select)
menu.show_all()
window.show_all()
Gtk.main()
