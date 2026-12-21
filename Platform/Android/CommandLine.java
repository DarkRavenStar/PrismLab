// Platform/Android/CommandLine.java
// Splits the intent extra "args" into the arguments of main(). Plain Java without Android types, so
// Tools/TestAndroid.py runs it on the build machine.
package org.prismlab.editor;

import java.util.ArrayList;

final class CommandLine {
    private CommandLine() {
    }

    // White space separates arguments. Single or double quotes keep the white space between them in one argument. A
    // backslash before a quote, a backslash or white space keeps that character, except inside single quotes; any
    // other backslash is itself. A quote left open runs to the end.
    static String[] split(String line) {
        ArrayList<String> words = new ArrayList<>();
        StringBuilder word = new StringBuilder();
        boolean hasWord = false;
        char quote = 0;
        for (int i = 0; i < line.length(); i++) {
            char c = line.charAt(i);
            if (c == '\\' && quote != '\'' && i + 1 < line.length() && isEscapable(line.charAt(i + 1))) {
                word.append(line.charAt(++i));
                hasWord = true;
            } else if (quote != 0) {
                if (c == quote) {
                    quote = 0;
                } else {
                    word.append(c);
                }
            } else if (c == '\'' || c == '"') {
                quote = c;
                hasWord = true;
            } else if (!Character.isWhitespace(c)) {
                word.append(c);
                hasWord = true;
            } else if (hasWord) {
                words.add(word.toString());
                word.setLength(0);
                hasWord = false;
            }
        }
        if (hasWord) {
            words.add(word.toString());
        }
        return words.toArray(new String[0]);
    }

    private static boolean isEscapable(char c) {
        return c == '\\' || c == '"' || c == '\'' || Character.isWhitespace(c);
    }
}
