// Custom react-plotly.js component built on the cartesian-only Plotly bundle.
// The app only renders "scatter" and "heatmap" traces, both of which live in
// the cartesian bundle, so we avoid pulling in the full plotly.js (3D/gl,
// mapbox, geo, ...) which dominates the JS payload.
// Not using TypeScript, as plotly is not TypeScript :(

import {useEffect, useRef} from "react";
import createPlotlyComponent from "react-plotly.js/factory";
// plotly.js is the cartesian bundle: package.json installs plotly.js-cartesian-dist-min under that name,
// which is also what satisfies react-plotly.js's peer dependency
import Plotly from "plotly.js";

const PlotlyPlot = createPlotlyComponent(Plotly);

// Plotly's `responsive` config follows the window only; a plot's own box also changes when the
// drawer opens or closes, so the plot is redrawn to its box whenever that resizes.
function Plot(props) {
    const observer = useRef(null);
    useEffect(() => () => observer.current?.disconnect(), []);
    const onInitialized = (figure, graphDiv) => {
        observer.current?.disconnect();
        // a hidden plot cannot be resized: Plotly rejects, and the redraw comes with the next data
        observer.current = new ResizeObserver(() => Plotly.Plots.resize(graphDiv).catch(() => {}));
        observer.current.observe(graphDiv);
        props.onInitialized?.(figure, graphDiv);
    };
    // The defaults of Plotly 3, which Plotly 4 changed: no "Share chart" button (it uploads the data to
    // cloud.plotly.com), and a downloaded image is called newplot.png
    const config = {showSendToCloud: false, toImageButtonOptions: {filename: "newplot"}, ...props.config};
    return <PlotlyPlot {...props} config={config} onInitialized={onInitialized}/>;
}

export default Plot;
