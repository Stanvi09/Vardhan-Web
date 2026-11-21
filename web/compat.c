/* compat.c - the Debian/Ubuntu Emscripten (3.1.x) GLFW port predates this call,
 * which raylib 5.5 uses only to watch for HiDPI scale changes. */
void *glfwSetWindowContentScaleCallback(void *window, void *callback) { (void)window; (void)callback; return 0; }
