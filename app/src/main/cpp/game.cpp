#include "engine.h"

namespace xcom {

// ---- Renderer stubs (no EGL; lets the .so link and the activity launch) ----
bool Renderer::Init(void* window) { (void)window; return true; }
void Renderer::Shutdown() {}
void Renderer::Resize(int w, int h) { (void)w; (void)h; }
void Renderer::RenderFrame(const Camera& cam) { (void)cam; }
void Renderer::DrawStatusScreen(const std::string& title, const std::string& line, float progress) {
    (void)title; (void)line; (void)progress;
}
bool Renderer::IsReady() const { return true; }
double Renderer::Fps() const { return 0.0; }
int Renderer::Width() const { return 0; }
int Renderer::Height() const { return 0; }
bool XCom_SwapBuffers(Renderer& renderer) { (void)renderer; return true; }

// ---- Game stubs ----
bool Game::Init(const std::string& assetRoot) { assetRoot_ = assetRoot; failed_ = "stub"; return false; }
void Game::Shutdown() { audio_.Shutdown(); mapPackage_.reset(); texPackages_.clear(); batchTextures_.clear(); textureCache_.clear(); geometry_ = MapGeometry(); }
void Game::Update(float dt, const InputState& input) { (void)dt; (void)input; }
void Game::Render(Renderer& renderer) { (void)renderer; }
void Game::ReportProgress(const std::string& msg) { (void)msg; }
void Game::NextMap() {}
void Game::PrevMap() {}

} // namespace xcom
