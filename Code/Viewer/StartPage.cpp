// The start screen: open a capture, open the demo, or connect to a running application.
#include <Viewer/ViewerApp.h>

#include <filesystem>

namespace ppv
{
  namespace
  {
    plStringView SV(std::string_view s)
    {
      return plStringView(s.data(), static_cast<plUInt32>(s.size()));
    }
  } // namespace

  void ViewerApp::DrawStartPage(const plRectFloat& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;

    const float totalW = plMath::Min(rect.width - 64.0f, 1040.0f);
    const float gap = 20.0f;
    const float leftW = plMath::Round((totalW - gap) * 0.58f);
    const float rightW = totalW - gap - leftW;
    const float x0 = rect.x + (rect.width - totalW) * 0.5f;
    const float cardH = plMath::Min(rect.height - 150.0f, 440.0f);
    float y = rect.y + plMath::Max(28.0f, (rect.height - cardH - 96.0f) * 0.4f);

    Text(plRectFloat(x0, y, totalW, 34.0f), "See where every frame goes", 24.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    y += 40.0f;
    Text(plRectFloat(x0, y, totalW, 20.0f), "Open a capture file, or connect to a running C or C++ application that uses the Plasma Profiler SDK.", 13.5f, T.m_TextDim);
    y += 40.0f;

    // --- captures ---
    const plRectFloat left(x0, y, leftW, cardH);
    Panel(left);
    {
      float cx = left.x + 20.0f;
      float cy = left.y + 18.0f;
      Text(plRectFloat(cx, cy, 300.0f, 20.0f), "Captures", 15.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      cy += 34.0f;
      if (ToolButton(cx, cy, "Open a capture\xE2\x80\xA6", plUiButtonStyle::Primary, false, plUiIcons::kFolder))
        OpenFileDialog(false);
      if (ToolButton(cx, cy, "Open the demo capture"))
        SetSession(Session::Demo());
      m_Ui.SetTooltip("A made-up game loop with every kind of data, to try the viewer without an application.");
      cy += 46.0f;

      cx = left.x + 20.0f;
      Text(plRectFloat(cx, cy, 300.0f, 14.0f), "RECENT", 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      cy += 22.0f;
      if (m_Recent.empty())
        m_Ui.Label(plUiFontSlot::Body, plRectFloat(cx, cy, left.width - 40.0f, 40.0f), "Captures you open or save are listed here. Capture files end in .plprof.", 12.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiTextVAlign::Top, true);

      std::string toOpen;
      for (std::size_t i = 0; i < m_Recent.size() && cy + 40.0f < left.y + left.height - 10.0f; ++i)
      {
        const std::filesystem::path path(std::u8string(m_Recent[i].begin(), m_Recent[i].end()));
        const std::u8string name8 = path.filename().u8string();
        const std::u8string folder8 = path.parent_path().u8string();
        const std::string name(name8.begin(), name8.end());
        const std::string folder(folder8.begin(), folder8.end());

        const plRectFloat item(left.x + 10.0f, cy, left.width - 20.0f, 40.0f);
        bool hovered = false;
        if (m_Ui.ButtonBehavior(m_Ui.GetId(0x5E000000ull + i), item, &hovered))
          toOpen = m_Recent[i];
        if (hovered)
          b.AddRect(item, T.m_RowHover, plUiTheme::Slant(6.0f));
        b.AddPath(plUiIcons::kFile, plRectFloat(item.x + 10.0f, item.y + 12.0f, 14.0f, 16.0f), T.m_TextDim);
        Text(plRectFloat(item.x + 34.0f, item.y + 3.0f, item.width - 44.0f, 18.0f), name, 13.0f, T.m_Text);
        plStringBuilder elided;
        m_Ui.ElideText(plUiFontSlot::Body, SV(folder), 11.5f, item.width - 44.0f, elided);
        m_Ui.Label(plUiFontSlot::Body, plRectFloat(item.x + 34.0f, item.y + 21.0f, item.width - 44.0f, 15.0f), elided, 11.5f, T.m_TextFaint);
        cy += 42.0f;
      }
      if (!toOpen.empty())
        OpenFile(toOpen, false);
    }

    // --- live ---
    const plRectFloat right(x0 + leftW + gap, y, rightW, cardH);
    Panel(right);
    {
      const float cx = right.x + 20.0f;
      const float cw = right.width - 40.0f;
      float cy = right.y + 18.0f;
      Text(plRectFloat(cx, cy, cw, 20.0f), "Running application", 15.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      cy += 30.0f;
      m_Ui.Label(plUiFontSlot::Body, plRectFloat(cx, cy, cw, 54.0f), "Start the application first. It listens for the viewer on port 8086 unless it was set up differently.", 12.5f, T.m_TextDim, plUiTextHAlign::Left, plUiTextVAlign::Top, true);
      cy += 52.0f;

      Text(plRectFloat(cx, cy, cw, 14.0f), "ADDRESS", 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      cy += 20.0f;
      const float buttonW = 96.0f;
      plUiTextEditOptions options;
      options.m_sPlaceholder = "host:port";
      options.m_Font = plUiFontSlot::Mono;
      bool committed = false;
      plUiTextEdit::Draw(m_Ui, m_Ui.GetId("ConnectAddress"), plRectFloat(cx, cy, cw - buttonW - 8.0f, 30.0f), m_ConnectAddress, options, &committed);
      const bool connect = m_Ui.Button(m_Ui.GetId("ConnectButton"), plRectFloat(cx + cw - buttonW, cy, buttonW, 30.0f), "Connect", plUiButtonStyle::Primary);
      if ((connect || committed) && !m_ConnectAddress.m_sText.IsEmpty())
        ConnectTo(m_ConnectAddress.m_sText.GetData());
      cy += 50.0f;

      m_Ui.HLine(cx, cy, cw, T.m_Line);
      cy += 16.0f;
      Text(plRectFloat(cx, cy, cw, 14.0f), "ADD THE SDK TO YOUR CODE", 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      cy += 22.0f;
      const char* const code[] = {"plp_init(&config);", "PLP_FRAME();            // once per frame", "PLP_SCOPE(\"Physics.Step\");", "PLP_COUNTER(\"Draw calls\", n);"};
      const plRectFloat codeRect(cx, cy, cw, 22.0f * PL_ARRAY_SIZE(code) + 16.0f);
      if (codeRect.y + codeRect.height < right.y + right.height - 10.0f)
      {
        b.AddRect(codeRect, T.m_Field, 4.0f);
        b.PushClip(codeRect);
        for (plUInt32 i = 0; i < PL_ARRAY_SIZE(code); ++i)
          Mono(plRectFloat(codeRect.x + 12.0f, codeRect.y + 8.0f + 22.0f * static_cast<float>(i), cw, 22.0f), code[i], 12.0f, T.m_TextDim);
        b.PopClip();
      }
    }

    Text(plRectFloat(x0, left.y + cardH + 16.0f, totalW, 18.0f), "Ctrl+O opens a capture, Ctrl+L connects, Ctrl+K searches every command.", 12.0f, T.m_TextFaint);
  }
} // namespace ppv
