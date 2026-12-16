#include "engine.h"

namespace xcom {

bool Game::Init(const std::string& assetRoot) {
    assetRoot_ = assetRoot;
    failed_ = "Game module not built (stub)";
    return false;
}
void Game::Shutdown() {
    audio_.Shutdown();
    mapPackage_.reset();
    texPackages_.clear();
    batchTextures_.clear();
    textureCache_.clear();
    geometry_ = MapGeometry();
}
void Game::Update(float dt, const InputState& input) {
    (void)dt; (void)input;
}
void Game::Render(Renderer& renderer) {
    (void)renderer;
}
void Game::ReportProgress(const std::string& msg) {
    (void)msg;
}
void Game::NextMap() {}
void Game::PrevMap() {}

} // namespace xcom
