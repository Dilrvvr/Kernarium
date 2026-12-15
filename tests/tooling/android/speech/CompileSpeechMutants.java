// SPDX-License-Identifier: GPL-2.0-or-later
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

import javax.tools.ToolProvider;

/** Compiles each mutant against the clean classes in a separate compiler task. */
public final class CompileSpeechMutants {
    public static void main(String[] args) throws IOException {
        var compiler = ToolProvider.getSystemJavaCompiler();
        try (var files = compiler.getStandardFileManager(null, null, null)) {
            for (int i = 1; i < args.length; ++i) {
                Path source = Path.of(args[i]);
                var options = List.of("--release", "17", "-Xlint:all", "-Werror",
                        "-cp", args[0], "-d", source.getParent().toString());
                var units = files.getJavaFileObjects(source);
                if (!compiler.getTask(null, files, null, options, null, units).call()) {
                    throw new IllegalStateException("could not compile mutant " + source);
                }
            }
        }
    }
}
