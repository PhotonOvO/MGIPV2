#pragma once

#include "GlfwSdl3Compat.h"
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace demo::app
{
  // Main-thread values. No window, editor or ImGui pointers cross the frame boundary.
  struct NavigationInput
  {
    glm::vec3 movement{};
    glm::vec2 mouseDelta{};
    bool toggleFullscreen{};
  };

  class WindowInput
  {
  public:
    NavigationInput sample(GLFWwindow* window, bool suppressed)
    {
      NavigationInput input{};
      if(!suppressed)
      {
        const auto down = [window](int key) { return glfwGetKey(window, key) == GLFW_PRESS; };
        input.movement = glm::vec3(down(GLFW_KEY_D) - down(GLFW_KEY_A),
                                   down(GLFW_KEY_Q) - down(GLFW_KEY_E),
                                   down(GLFW_KEY_W) - down(GLFW_KEY_S));
        const bool fullscreen = down(GLFW_KEY_F11);
        input.toggleFullscreen = fullscreen && !m_previousF11;
        m_previousF11 = fullscreen;
      }

      const bool capture = !suppressed && glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS;
      if(capture != m_captured)
        glfwSetInputMode(window, GLFW_CURSOR, capture ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
      if(capture)
      {
        double x{}, y{};
        glfwGetCursorPos(window, &x, &y);
        if(m_captured)
          input.mouseDelta = glm::vec2(static_cast<float>(x - m_lastPosition.x),
                                       static_cast<float>(y - m_lastPosition.y));
        m_lastPosition = glm::vec2(static_cast<float>(x), static_cast<float>(y));
      }
      m_captured = capture;
      return input;
    }

  private:
    bool m_previousF11{};
    bool m_captured{};
    glm::vec2 m_lastPosition{};
  };

  class WindowMode
  {
  public:
    bool fullscreen() const noexcept { return m_fullscreen; }

    bool enter(GLFWwindow* window)
    {
      GLFWmonitor* monitor = glfwGetPrimaryMonitor();
      const GLFWvidmode* mode = glfwGetVideoMode(monitor);
      if(!monitor || !mode)
        return false;
      glfwGetWindowPos(window, &m_x, &m_y);
      glfwGetWindowSize(window, &m_width, &m_height);
      glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_FALSE);
      glfwSetWindowAttrib(window, GLFW_FLOATING, GLFW_TRUE);
      glfwSetWindowMonitor(window, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
      glfwFocusWindow(window);
      m_fullscreen = true;
      return true;
    }

    void leave(GLFWwindow* window)
    {
      glfwSetWindowAttrib(window, GLFW_FLOATING, GLFW_FALSE);
      glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_TRUE);
      glfwSetWindowMonitor(window, nullptr, m_x, m_y, m_width, m_height, 0);
      m_fullscreen = false;
    }

  private:
    bool m_fullscreen{};
    int m_x{}, m_y{}, m_width{800}, m_height{600};
  };
}
