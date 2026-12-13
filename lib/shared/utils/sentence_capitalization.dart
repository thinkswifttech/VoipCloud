import 'package:flutter/foundation.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter/services.dart';

/// Capitalizes the first letter of a message and the first letter after
/// `.`, `!`, `?` or a new line. Desktop keyboards do not do this on their own,
/// and mobile keyboards only do it while typing at the end.
///
/// Only the character just typed is changed, so deleting or pasting never
/// rewrites existing text.
class SentenceCapitalizationFormatter extends TextInputFormatter {
  const SentenceCapitalizationFormatter();

  @override
  TextEditingValue formatEditUpdate(
    TextEditingValue oldValue,
    TextEditingValue newValue,
  ) {
    final text = newValue.text;
    final cursor = newValue.selection.baseOffset;
    // One character typed at the end of the text; anything else is left alone.
    if (!newValue.selection.isCollapsed ||
        cursor != text.length ||
        text.length != oldValue.text.length + 1) {
      return newValue;
    }
    final typed = text[text.length - 1];
    if (typed.toUpperCase() == typed) return newValue;
    if (!_startsSentence(text.substring(0, text.length - 1))) return newValue;
    return newValue.copyWith(
      text: text.substring(0, text.length - 1) + typed.toUpperCase(),
    );
  }

  static bool _startsSentence(String before) {
    final trimmed = before.trimRight();
    if (trimmed.isEmpty) return true;
    final last = trimmed[trimmed.length - 1];
    // After punctuation a space (or new line) is required: "3.5" stays as is.
    if (last == '.' || last == '!' || last == '?') {
      return before.length > trimmed.length;
    }
    return before.endsWith('\n');
  }
}

/// Spell check is available on Android and iOS only.
SpellCheckConfiguration? messageSpellCheck() =>
    defaultTargetPlatform == TargetPlatform.android ||
        defaultTargetPlatform == TargetPlatform.iOS
    ? const SpellCheckConfiguration()
    : null;
