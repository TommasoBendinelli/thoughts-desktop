/*
    SPDX-FileCopyrightText: 2004 Enrico Ros <eros.kde@email.it>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

// reimplementing this
#include "preferencesdialog.h"

#include <KLocalizedString>

// single config pages
#include "dlgaccessibility.h"
#include "dlgagentprompts.h"
#include "dlgagents.h"
#include "dlgannotations.h"
#include "dlgdebug.h"
#include "dlggeneral.h"
#include "dlgpresentation.h"
#include "dlgreadaloud.h"

// Thoughts keeps Okular's pages that still configure what it shows: General, Accessibility (the
// color modes of View › Color Mode), Presentation and Annotations. Performance, Editor (inverse
// search in Kate, Kile, …) and the document backends' pages (EPub, FictionBook, Markdown,
// Mobipocket, Txt, PDF) are gone: their settings keep their defaults (Part no longer calls
// Document::fillConfigDialog).
PreferencesDialog::PreferencesDialog(QWidget *parent, KConfigSkeleton *skeleton, Okular::EmbedMode embedMode, const QString &editCmd)
    : KConfigDialog(parent, QStringLiteral("preferences"), skeleton)
{
    setWindowModality(Qt::ApplicationModal);

    Q_UNUSED(editCmd)
    m_general = new DlgGeneral(this, embedMode);
    m_accessibility = new DlgAccessibility(this);
    m_accessibilityPage = nullptr;
    m_presentation = nullptr;
    m_annotations = nullptr;
    m_annotationsPage = nullptr;
    m_signatures = nullptr;
    m_agentPrompts = nullptr;
    m_agents = nullptr;
#ifdef OKULAR_DEBUG_CONFIGPAGE
    m_debug = new DlgDebug(this);
#endif

    addPage(m_general, i18n("General"), QStringLiteral("okular"), i18n("General Options"));
    m_accessibilityPage = addPage(m_accessibility, i18n("Accessibility"), QStringLiteral("preferences-desktop-accessibility"), i18n("Accessibility Reading Aids"));
    if (embedMode == Okular::ViewerWidgetMode) {
        setWindowTitle(i18n("Configure Viewer"));
    } else {
        m_presentation = new DlgPresentation(this);
        m_annotations = new DlgAnnotations(this);
        addPage(m_presentation, i18n("Presentation"), QStringLiteral("view-presentation"), i18n("Options for Presentation Mode"));
        m_annotationsPage = addPage(m_annotations, i18n("Annotations"), QStringLiteral("draw-freehand"), i18n("Annotation Options"));
    }
    // This computer's agents and every computer's reply waker.
    m_agents = new DlgAgents(this);
    m_agentsPage = addPage(m_agents, i18n("Agents"), QStringLiteral("network-connect"), i18n("Agents and Their Wakers"));
    connect(m_agents, &DlgAgents::changed, this, &PreferencesDialog::updateButtons);
    // The review card texts to paste into an agent.
    m_agentPrompts = new DlgAgentPrompts(this);
    addPage(m_agentPrompts, i18n("Agent prompts"), QStringLiteral("edit-copy"), i18n("Review Card Texts for Agents"));
    connect(m_agentPrompts, &DlgAgentPrompts::changed, this, &PreferencesDialog::updateButtons);
    // The OpenRouter key of Read Aloud's cloud voice; its buttons save to the Keychain at once.
    addPage(new DlgReadAloud(this), i18n("Read Aloud"), QStringLiteral("text-speak"), i18n("Read Aloud's Cloud Voice"));
#ifdef OKULAR_DEBUG_CONFIGPAGE
    addPage(m_debug, "Debug", "system-run", "Debug options");
#endif
    setHelp(QStringLiteral("configure"), QStringLiteral("okular"));
}

void PreferencesDialog::switchToAccessibilityPage()
{
    if (m_accessibilityPage) {
        setCurrentPage(m_accessibilityPage);
    }
}

void PreferencesDialog::switchToAnnotationsPage()
{
    if (m_annotationsPage) {
        setCurrentPage(m_annotationsPage);
    }
}

void PreferencesDialog::switchToAgentsPage()
{
    if (m_agentsPage) setCurrentPage(m_agentsPage);
}

// KConfigDialog may ask before the Agent prompts page exists.
void PreferencesDialog::updateSettings()
{
    if (m_agentPrompts) m_agentPrompts->save();
    if (m_agents) m_agents->save();
}

void PreferencesDialog::updateWidgets()
{
    if (m_agentPrompts) m_agentPrompts->load();
    if (m_agents) m_agents->load();
}

void PreferencesDialog::updateWidgetsDefault()
{
    if (m_agentPrompts) m_agentPrompts->setDefaults();
    if (m_agents) m_agents->setDefaults();
}

bool PreferencesDialog::hasChanged()
{
    return (m_agentPrompts && m_agentPrompts->hasChanged()) || (m_agents && m_agents->hasChanged());
}

bool PreferencesDialog::isDefault()
{
    return (!m_agentPrompts || m_agentPrompts->isDefault()) && (!m_agents || m_agents->isDefault());
}
