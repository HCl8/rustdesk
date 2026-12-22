import 'package:flutter/widgets.dart';

/// Restricts the native video layer to a window with one remote session.
class WaylandVideoScope extends InheritedWidget {
  const WaylandVideoScope({
    required this.allowed,
    required super.child,
    super.key,
  });

  final bool allowed;

  static bool allows(BuildContext context) =>
      context.dependOnInheritedWidgetOfExactType<WaylandVideoScope>()
          ?.allowed ??
      false;

  @override
  bool updateShouldNotify(WaylandVideoScope oldWidget) =>
      allowed != oldWidget.allowed;
}
