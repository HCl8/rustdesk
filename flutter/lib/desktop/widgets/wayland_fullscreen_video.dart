import 'package:flutter/widgets.dart';

/// Restricts the native video layer to a window with one remote session.
class WaylandFullscreenVideoScope extends InheritedWidget {
  const WaylandFullscreenVideoScope({
    required this.allowed,
    required super.child,
    super.key,
  });

  final bool allowed;

  static bool allows(BuildContext context) =>
      context.dependOnInheritedWidgetOfExactType<WaylandFullscreenVideoScope>()
          ?.allowed ??
      false;

  @override
  bool updateShouldNotify(WaylandFullscreenVideoScope oldWidget) =>
      allowed != oldWidget.allowed;
}
