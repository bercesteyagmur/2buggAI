# kotlin_sample

Tiny Spring Boot + Gradle (Kotlin DSL) project with one Kotlin type error in
`src/main/kotlin/demo/Main.kt`, used by `tests/run_mock_tests.sh` (case "kotlin").

`gradlew` is a stand-in for the Gradle wrapper so the test needs no network and no Kotlin
compiler: it prints the Kotlin compiler error while the bug is in `Main.kt` and otherwise
builds `build/libs/app.jar` (needs `javac` and `jar`). `gradle/wrapper/gradle-wrapper.jar` is an
empty placeholder (the tool only uses `gradlew` when the wrapper jar exists).
