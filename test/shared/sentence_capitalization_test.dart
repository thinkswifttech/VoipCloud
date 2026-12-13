import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:phone_app/shared/utils/sentence_capitalization.dart';

String typed(String before, String char) {
  const formatter = SentenceCapitalizationFormatter();
  final result = formatter.formatEditUpdate(
    TextEditingValue(
      text: before,
      selection: TextSelection.collapsed(offset: before.length),
    ),
    TextEditingValue(
      text: before + char,
      selection: TextSelection.collapsed(offset: before.length + 1),
    ),
  );
  return result.text;
}

void main() {
  test('capitalizes the first letter and after sentence ends', () {
    expect(typed('', 'h'), 'H');
    expect(typed('Hi. ', 'w'), 'Hi. W');
    expect(typed('Really? ', 'y'), 'Really? Y');
    expect(typed('Stop! ', 'o'), 'Stop! O');
    expect(typed('Line one\n', 't'), 'Line one\nT');
  });

  test('leaves other typing alone', () {
    expect(typed('Hi', 'x'), 'Hix');
    expect(typed('It costs 3.', '5'), 'It costs 3.5');
    expect(typed('version 3.', 'x'), 'version 3.x');
    expect(typed('Hi.', 'x'), 'Hi.x');
  });

  test('does not rewrite pasted or deleted text', () {
    const formatter = SentenceCapitalizationFormatter();
    const pasted = TextEditingValue(
      text: 'hello. world',
      selection: TextSelection.collapsed(offset: 12),
    );
    expect(
      formatter.formatEditUpdate(TextEditingValue.empty, pasted).text,
      'hello. world',
    );
  });
}
